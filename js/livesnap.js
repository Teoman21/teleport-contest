// js/livesnap.js — Livesnap portable saves (phase2/state/FIELDS.md).
//
// A Livesnap record is the game's whole state at a command boundary,
// described by meaning: the hero, the levels, monsters, objects, PRNG
// states, module state.  This port runs NetHack's own C (compiled into
// js/nethack-c.js), so the record is written from and read back into the
// C structures themselves, by C code compiled into the same file:
//
//   wasm/livesnap.c         export: ext_livesnap_export()
//   wasm/livesnap-import.c  import: ext_livesnap_import()
//   wasm/livesnap-tables.*  the ruleset's keys (object, monster, property,
//                           skill, terrain ... names), generated from the
//                           kit's registry by wasm/gen-livesnap-tables.mjs;
//                           a key is looked up by its C index or value
//
// This file wraps the C's bundle in the session envelope (FIELDS.md
// section 0), adds what only the JavaScript side knows, and prepares a
// record for the C to read.
//
// Export (session.exportLivesnap, at a command boundary: parse() waiting
// for the next command key)
//
//   ext_livesnap_export() returns the bundle as JSON text.  Each put_*
//   function writes one record of FIELDS.md, reading NetHack's globals:
//   put_global_document() (identity, time, the core and display ISAAC64
//   streams word by word, player, gameplay flags, the hero from `u` with
//   equipment as references, dungeon tables, discoveries in disco[] order,
//   quest and artifact progress, the hero's inventory and migrating things,
//   the timer queue, command context, message history from the tty ring),
//   put_level_document() (the map as columns read from levl[][], rooms,
//   doors, monsters, objects with their containers, traps, engravings,
//   stairs, gas-cloud regions, light sources, exclusion zones, the hero's
//   track, and the Quendor map descriptions) and put_presentation() (the
//   message window rows as the screen shows them).  IDs follow FIELDS.md:
//   monster:<m_id>, object:<o_id>, room:<rooms[] slot>, level:<ledger>.
//   The current level is read live.  Every other level is written when the
//   hero leaves it (goto_level() calls ext_livesnap_leave_level() just
//   before savelev()), because its level file does not change while he is
//   away; the export repeats that text.  A few facts NetHack keeps in
//   function statics (align_shift()'s monster weighting cache, the
//   cannibalism and boulder-message moves, the cleaver's swing ...) are
//   kept at file scope in this build (`#define x ext_x` at each site) so a
//   record can carry them.  Here the envelope gets the launch config (only
//   the enabled modules' sources), settings.historyEnabled (the `undo`
//   option), the modules extension (each enabled module's api.state, kept
//   in C memory by wasm/ext.c, and the types it added) and the manifest's
//   sorted list of required extensions.
//
// Import (importLivesnap)
//
//   resumeConfig() refuses a record whose launch settings or module bytes
//   differ from the judge's config.  recordForImport() puts back every
//   field a record left at its schema default, so the C reads complete
//   records.  The engine writes the record to /nh/livesnap-import.json and
//   starts the game; where NetHack would restore a save file
//   (sys/unix/unixmain.c), ext_livesnap_import_begin() names the hero from
//   it (no name prompt) and ext_livesnap_import() rebuilds the game in the
//   order dorecover() rebuilds one from a file:
//
//     1. newgame()'s static set-up: object and dungeon tables, role,
//        artifacts, the enabled modules (with their saved api.state); the
//        record then overrides every random choice made here (object
//        description shuffles, dungeon level placement, special levels);
//     2. the global part: dungeon numbers and chains, knowledge, progress,
//        the hero, inventory and migrating monsters and objects, history,
//        command context, function statics;
//     3. every other level, built in memory and written to its level file
//        with savelev(), stamped with its lastActiveMove; its timers go
//        with it;
//     4. the current level, then dorecover()'s closing steps: vision,
//        docrt(), the status lines, the message window painted as the
//        presentation part says, the Quendor reflection overlays rebuilt
//        from module state;
//     5. last, the PRNG states from the record, so nothing drawn while
//        rebuilding counts: an import draws no PRNG calls.
//
//   The game then goes on from the same command boundary
//   (ext_moveloop_resumed() in allmain.c enters moveloop_core() at its
//   rhack() call), with none of a restore's arrival messages or effects.
//   The observation has rng: [] and animationFrames: [], and the undo
//   history starts fresh at the restored point.
//
// Undo and Livesnap share one property: all of this state is in the
// engine's memory (module state and the stored level documents too), so
// undo, which restores memory pages, restores it as well.

const MODULES = 'ai.mazesofmenace.phase2.modules.v1';

// The record of `engine`'s game, which is at a command boundary.
export function exportSession(engine) {
    const { M, config, extensions: host } = engine;
    const game = JSON.parse(M.UTF8ToString(M._ext_livesnap_export()));
    if (host.loaded.length) game.parts.global.extensions[MODULES] = modulesExtension(M, host);
    game.manifest.requirements = requirements(game);
    return {
        format: 'mazes-phase2-session-3',
        config: launchConfig(config, host),
        settings: { historyEnabled: !!M._js_undo_enabled() },
        game,
    };
}

// The launch settings a resumed game needs: only the modules enabled in
// this game, and never historyLimit (a host setting).
function launchConfig(config, host) {
    const out = {
        seed: config.seed,
        datetime: config.datetime,
        tzOffset: config.tzOffset ?? 0,
        nethackrc: config.nethackrc,
    };
    if (config.unix_username !== undefined) out.unix_username = config.unix_username;
    if (config.configfile_path !== undefined) out.configfile_path = config.configfile_path;
    const enabled = host.enabledRecords();
    if (enabled.length) out.jsModules = enabled.map(({ id, entry, files }) => ({ id, entry, files }));
    return out;
}

// The enabled modules, in config order, with what each stored through
// api.state, and the object, monster and artifact types they added.
function modulesExtension(M, host) {
    return {
        modules: host.loaded.map(({ mod, exports }) => ({
            id: mod.id,
            version: mod.version,
            namespace: exports.content?.namespace ?? null,
        })),
        moduleState: Object.fromEntries(host.loaded.map(({ mod, index }) => [mod.id, host.readState(index)])),
        ...JSON.parse(M.UTF8ToString(M._ext_livesnap_types())),
    };
}

// The extension keys present in the bundle's parts, sorted.
function requirements(game) {
    const keys = new Set();
    for (const part of Object.values(game.parts))
        for (const key of Object.keys(part.extensions ?? {})) keys.add(key);
    return [...keys].sort();
}

// ── Resuming a record ──

function refuse(why) {
    throw new Error(`importLivesnap: ${why}`);
}

const LAUNCH_KEYS = ['seed', 'datetime', 'tzOffset', 'nethackrc', 'unix_username', 'configfile_path'];

function sameModule(a, b) {
    if (!a || !b || a.id !== b.id || a.entry !== b.entry) return false;
    const fa = Object.keys(a.files ?? {}), fb = Object.keys(b.files ?? {});
    return fa.length === fb.length && fa.every((k) => a.files[k] === b.files?.[k]);
}

// The engine config that resumes `record` under the judge's `config`
// (FIELDS.md section 0, "Refusing a record"): the record's launch settings,
// all of `config`'s modules installed, and the host's history limit.
export function resumeConfig(record, config) {
    if (record?.format !== 'mazes-phase2-session-3' || !record.config || !record.game)
        refuse('not a mazes-phase2-session-3 record');
    const saved = record.config;
    config = config ?? saved;
    for (const key of LAUNCH_KEYS) {
        const a = key === 'tzOffset' ? (saved[key] ?? 0) : saved[key];
        const b = key === 'tzOffset' ? (config[key] ?? 0) : config[key];
        if (a !== b) refuse(`its ${key} differs from the launch config`);
    }
    const installed = config.jsModules ?? [];
    const enabled = saved.jsModules ?? [];
    let at = 0;
    for (const mod of enabled) {
        while (at < installed.length && installed[at].id !== mod.id) at++;
        if (at === installed.length || !sameModule(installed[at], mod))
            refuse(`module '${mod.id}' is not configured as the record has it`);
        at++;
    }
    // API.md "Versioning": a module's saved state stamped with another
    // version than the installed module's is refused
    const states = record.game.parts?.global?.extensions?.[MODULES]?.moduleState ?? {};
    for (const mod of installed) {
        const stamp = states[mod.id]?.schema_version;
        let version;
        try { version = JSON.parse(mod.files?.['module.json'] ?? '{}').version; } catch { version = undefined; }
        if (stamp !== undefined && stamp !== version)
            throw new TypeError(`importLivesnap: module '${mod.id}' state has schema_version ${stamp}, `
                + `the installed module is version ${version}`);
    }
    const out = { ...saved, jsModules: installed.length ? installed : enabled };
    if (config.historyLimit !== undefined) out.historyLimit = config.historyLimit;
    return out;
}

// The record's enabled modules and their saved state, for the host.
export function resumeModules(record) {
    const ext = record.game.parts?.global?.extensions?.[MODULES];
    return { modules: ext?.modules ?? [], moduleState: ext?.moduleState ?? {} };
}

// ── Schema defaults ──
//
// A record may leave out any field that holds its schema default (the
// reference saves do).  The C reads every field, so before it does, the
// defaults are put back, as the kit's canonical comparison expands them
// (phase2/run-example.mjs: a field marked x-livesnap-default that is
// absent takes its default; oneOf arms are chosen by a shallow match).

let schemaPromise = null;
function livesnapSchema() {
    schemaPromise ??= import(new URL('../phase2/state/livesnap.schema.json', import.meta.url),
        { with: { type: 'json' } }).then((m) => m.default);
    return schemaPromise;
}

function resolve(root, node) {
    const overlays = [];
    while (node?.$ref?.startsWith('#/$defs/')) {
        const { $ref, ...rest } = node;
        if (Object.keys(rest).length) overlays.push(rest);
        node = root.$defs[$ref.slice(8)];
    }
    return overlays.length ? Object.assign({}, node, ...overlays.reverse()) : node;
}

function typeMatches(value, type) {
    if (type === 'null') return value === null;
    if (type === 'array') return Array.isArray(value);
    if (type === 'object') return value !== null && typeof value === 'object' && !Array.isArray(value);
    if (type === 'integer') return Number.isSafeInteger(value);
    return typeof value === type;
}

function fits(value, node) {
    if (!node) return false;
    if (node.type !== undefined && ![node.type].flat().some((t) => typeMatches(value, t))) return false;
    if ('const' in node && JSON.stringify(value) !== JSON.stringify(node.const)) return false;
    if (node.enum && !node.enum.some((v) => JSON.stringify(v) === JSON.stringify(value))) return false;
    return true;
}

function branchMatches(value, arm, root) {
    const node = resolve(root, arm);
    if (!fits(value, node)) return false;
    if (value === null || typeof value !== 'object' || Array.isArray(value)) return true;
    if ((node.required ?? []).some((k) => !(k in value))) return false;
    return Object.entries(node.properties ?? {})
        .every(([k, p]) => !(k in value) || fits(value[k], resolve(root, p)));
}

function withDefaults(value, raw, root) {
    let node = resolve(root, raw);
    for (let guard = 0; node && (node.oneOf || node.anyOf) && guard < 8; guard++) {
        const arms = node.oneOf ?? node.anyOf;
        node = resolve(root, arms.find((arm) => branchMatches(value, arm, root)) ?? arms[0]);
    }
    if (Array.isArray(value)) return node?.items ? value.map((v) => withDefaults(v, node.items, root)) : value;
    if (value === null || typeof value !== 'object') return value;
    const out = {};
    const props = node?.properties ?? {};
    for (const [k, p] of Object.entries(props)) {
        if (k in value) out[k] = withDefaults(value[k], p, root);
        else if (p?.['x-livesnap-default'] === true) out[k] = structuredClone(p.default);
    }
    const extra = node?.additionalProperties && typeof node.additionalProperties === 'object'
        ? node.additionalProperties : null;
    for (const [k, v] of Object.entries(value))
        if (!(k in props)) out[k] = extra ? withDefaults(v, extra, root) : v;
    return out;
}

// The record as the C reads it: its game bundle with every default filled.
export async function recordForImport(record) {
    const schema = await livesnapSchema();
    return { ...record, game: withDefaults(record.game, schema.$defs.bundle, schema) };
}
