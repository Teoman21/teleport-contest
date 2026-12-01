// js/livesnap.js — Livesnap portable saves (phase2/state/FIELDS.md).
//
// A Livesnap record is the game's whole state at a command boundary,
// described by meaning: the hero, the levels, monsters, objects, PRNG
// states, module state.  The compiled game writes the bundle itself
// (wasm/livesnap.c, ext_livesnap_export): the manifest, the global part,
// a part per level (the current one read live, the others as they were
// when the hero left them) and the presentation part.  This file wraps the
// bundle in the session envelope (FIELDS.md section 0) and adds what only
// the JavaScript side knows: the launch config, the undo preference, the
// enabled extension modules with their saved state, and the manifest's
// list of required extensions.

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
