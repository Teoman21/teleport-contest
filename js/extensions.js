// extensions.js — the host side of the Phase II extension API
// (phase2/extensions/API.md).
//
// An extension module is a tree of ES modules plus a static module.json.
// The judge hands each configured module to createSession() as
// { id, entry, files }; this host
//
//   - checks every module.json and lists the modules (the `?` selector and
//     the `mods` option choose from that listing alone);
//   - once character creation has fixed the selection, imports the enabled
//     modules from memory (data: URLs), declares their types and branch to
//     the game, and runs each one's install(api);
//   - builds the `api` each module sees, and runs its listeners when the
//     game reports an event.
//
// The game side is wasm/ext.c, compiled into js/nethack-c.js: it calls in
// through Module.nhExt (this object) and is called through its exported
// ext_* functions.  Module code runs while the game waits inside a hook, and
// may itself make the game read keys (a --More--, api.yn), so operations
// that can do that go through call(), which lets the game pause inside them.

// What a module.json may hold (API.md, "Module identity and loading").
const MODULE_ID = /^[a-z][a-z0-9_-]{1,31}$/;
const PRINTABLE = /^[ -~]*$/;
const BRANCHES = ['sokoban', 'mines', 'quest', 'ludios', 'gehennom', 'vlad', 'planes', 'tutorial'];
const SUPPORTED_BRANCHES = ['sokoban'];
const MODULE_PATH = /^(?!\/)(?!.*(?:^|\/)\.\.(?:\/|$))[A-Za-z0-9._/-]+\.mjs$/;
const MODULE_JSON_FIELDS = ['id', 'version', 'name', 'description', 'defaultEnabled', 'entry',
    'replaces', 'adds'];

// The events of API.md section 3 and how each one's listener loop ends.
const STOP_AT_FALSE = ['cmd_before', 'hero_step', 'hero_kick', 'hero_climb', 'pick_lock',
    'monster_action', 'monster_attack_hero', 'attack_monster', 'hero_attack_monster'];
const STOP_AT_TRUE = ['monster_lifesave', 'chat', 'object_used'];
const STOP_AT_TEXT = ['door_message'];
const RUN_ALL = ['hero_bump', 'pickup', 'monster_killed', 'level_leave', 'level_travel',
    'end_turn'];
const EVENTS = new Set([...STOP_AT_FALSE, ...STOP_AT_TRUE, ...STOP_AT_TEXT, ...RUN_ALL]);

// Hook answers, as wasm/ext.h numbers them.
const PASS = 0, TRUE = 1, FALSE = 2, HANDLED = 3, USED_UP = 4, TEXT = 5;

// Names a module may use for monster fields, and NetHack's numbers for them.
const COLORS = {
    black: 0, red: 1, green: 2, brown: 3, blue: 4, magenta: 5, cyan: 6, gray: 7,
    orange: 9, 'light green': 10, yellow: 11, 'light blue': 12, 'light magenta': 13,
    'light cyan': 14, white: 15, purple: 5, 'light purple': 13, 'bright purple': 13,
    grey: 7, 'bright red': 9, 'bright green': 10, 'bright blue': 12,
    'bright magenta': 13, 'bright cyan': 14,
};
const SOUNDS = { silent: 0, bark: 1, mew: 2, roar: 3, growl: 5, squeak: 6, squawk: 7,
    chirp: 8, hiss: 9, buzz: 10, grunt: 11, neigh: 12, moo: 13, wail: 14 };
const ATTACK_TYPES = { claw: 1, bite: 2, kick: 3, butt: 4, touch: 5, sting: 6, hug: 7,
    spit: 10, breath: 12, gaze: 15, tentacle: 16, weapon: 254 };
const DAMAGE_TYPES = { physical: 0, magic_missile: 1, fire: 2, cold: 3, sleep: 4, shock: 6,
    poison: 7, acid: 8, blind: 11, stun: 12, slow: 13, paralyze: 14, drain_life: 15,
    drain_energy: 16, wound_legs: 17, stick: 19, rust: 24, confuse: 25,
    drain_dexterity: 30, drain_constitution: 31, disease: 33, decay: 34,
    hallucinate: 36, corrode: 42 };
const RESISTANCES = { fire: 0x01, cold: 0x02, sleep: 0x04, disintegration: 0x08,
    shock: 0x10, poison: 0x20, acid: 0x40, stone: 0x80 };
const BUC = { blessed: 1, cursed: -1, uncursed: 0 };
const DIETS = { none: 0, carnivore: 0x20000000, herbivore: 0x40000000,
    omnivore: 0x60000000, metal: 0x80000000 };
const MATERIALS = ['mysterious', 'liquid', 'wax', 'organic', 'flesh', 'paper', 'cloth',
    'leather', 'wooden', 'bone', 'dragonhide', 'iron', 'metal', 'copper', 'silver', 'gold',
    'platinum', 'mithril', 'plastic', 'glass', 'gemstone', 'stone'];

// An api.selection.area() value: Lua text for sp_lev's selection.
const SELECTION = Symbol('selection');

function refuse(id, rule) {
    throw new Error(`extension module '${id}': ${rule}`);
}

// ── The listing ──

// Check one { id, entry, files } record and its module.json.
function readListing(record) {
    const id = record?.id;
    if (!record || typeof record !== 'object' || Array.isArray(record))
        refuse(id, 'its record is not an object');
    for (const key of Object.keys(record))
        if (!['id', 'entry', 'files'].includes(key)) refuse(id, `its record has a field '${key}'`);
    if (typeof id !== 'string' || !MODULE_ID.test(id)) refuse(id, 'its id is invalid');
    const files = record.files;
    if (!files || typeof files !== 'object') refuse(id, 'it has no files');
    for (const [path, text] of Object.entries(files)) {
        if (path !== 'module.json' && !MODULE_PATH.test(path)) refuse(id, `bad file path ${path}`);
        if (typeof text !== 'string') refuse(id, `${path} is not text`);
    }
    if (typeof record.entry !== 'string' || !(record.entry in files) || record.entry === 'module.json')
        refuse(id, 'its entry is not one of its files');
    let json;
    try {
        json = JSON.parse(files['module.json']);
    } catch {
        refuse(id, 'module.json is not JSON');
    }
    if (!json || typeof json !== 'object' || Array.isArray(json)) refuse(id, 'module.json is not an object');
    for (const key of Object.keys(json))
        if (!MODULE_JSON_FIELDS.includes(key)) refuse(id, `module.json has a field '${key}'`);
    if (json.id !== id) refuse(id, 'module.json id differs from the record');
    if (!Number.isSafeInteger(json.version) || json.version < 1) refuse(id, 'version must be a positive integer');
    if (typeof json.name !== 'string' || !json.name.length || json.name.length > 60 || !PRINTABLE.test(json.name))
        refuse(id, 'name must be 1 to 60 printable characters');
    if (typeof json.description !== 'string' || json.description.length > 160
        || !PRINTABLE.test(json.description))
        refuse(id, 'description must be 0 to 160 printable characters');
    if (typeof json.defaultEnabled !== 'boolean') refuse(id, 'defaultEnabled must be true or false');
    if (json.entry !== record.entry) refuse(id, 'module.json entry differs from the record');
    if ('replaces' in json && !BRANCHES.includes(json.replaces)) refuse(id, `cannot replace '${json.replaces}'`);
    if ('replaces' in json && !SUPPORTED_BRANCHES.includes(json.replaces))
        refuse(id, `this host cannot replace the branch '${json.replaces}'`);
    if ('adds' in json) refuse(id, 'this host cannot add an unconnected branch');
    return { id, entry: record.entry, files, version: json.version, name: json.name,
        description: json.description, defaultEnabled: json.defaultEnabled,
        replaces: json.replaces ?? null };
}

// The `mods` option's list (API.md "The mods option"): ids, lowercase, once.
function modsList(value) {
    const names = value.split(/[\s+]+/).filter(Boolean).map((s) => s.toLowerCase());
    if (names.length === 1 && names[0] === 'none') return [];
    return [...new Set(names)];
}

// ── Lua text for api.des.* (the level builder runs NetHack's own des.*) ──

function luaString(s) {
    let out = '"';
    for (const ch of new TextEncoder().encode(String(s))) {
        if (ch === 0x22 || ch === 0x5c) out += `\\${String.fromCharCode(ch)}`;
        else if (ch < 0x20 || ch >= 0x7f) out += `\\${ch}`;
        else out += String.fromCharCode(ch);
    }
    return `${out}"`;
}

// ── Module code from memory ──

function base64(text) {
    const bytes = new TextEncoder().encode(text);
    let bin = '';
    for (let i = 0; i < bytes.length; i += 0x8000)
        bin += String.fromCharCode.apply(null, bytes.subarray(i, i + 0x8000));
    return btoa(bin);
}

// Relative import specifiers ('./x.mjs', '../y.mjs') in static imports,
// re-exports and dynamic import().
const IMPORT_SPECIFIER = /(\bimport\s*\(\s*|\bimport\s+(?:[\w*{}\s,$]+?\s+from\s+)?|\bexport\s+[\w*{}\s,$]*?\s*from\s+)(['"])(\.{1,2}\/[^'"]+)\2/g;

function resolvePath(from, spec) {
    const parts = from.split('/').slice(0, -1);
    for (const seg of spec.split('/')) {
        if (seg === '..') parts.pop();
        else if (seg !== '.') parts.push(seg);
    }
    return parts.join('/');
}

// data: URLs for a module tree, each file's relative imports pointing at
// its dependencies' URLs.  `stamp` makes this game's copies its own
// instances (no module-scope state survives from another game).
function moduleUrls(mod, stamp) {
    const urls = new Map();
    const visiting = new Set();
    const urlOf = (path) => {
        if (urls.has(path)) return urls.get(path);
        if (!(path in mod.files) || path === 'module.json') refuse(mod.id, `cannot import ${path}`);
        if (visiting.has(path)) refuse(mod.id, `circular import of ${path}`);
        visiting.add(path);
        const text = mod.files[path].replace(IMPORT_SPECIFIER,
            (_, head, q, spec) => `${head}${q}${urlOf(resolvePath(path, spec))}${q}`);
        visiting.delete(path);
        const url = `data:text/javascript;base64,${base64(`${text}\n//# ${stamp} ${mod.id}/${path}\n`)}`;
        urls.set(path, url);
        return url;
    };
    return urlOf(mod.entry);
}

let gamesLoaded = 0;

// ── The host ──

export class ExtensionHost {
    // jsModules: config.jsModules; mods: the rc's `mods` value (null when
    // the rc has none, '' for `!mods` or `mods:`).
    constructor(jsModules = [], mods = null) {
        this.modules = (jsModules ?? []).map(readListing);
        this.M = null;
        this.enabled = this.modules.map((m) => m.defaultEnabled);
        if (mods) this.applyMods(mods);
        else this.keepOnePerBranch();
        this.loaded = [];           // enabled modules, installed: { mod, index, exports }
        this.listeners = new Map(); // event -> [{ index, callback }]
        this.builders = new Map();  // branch level id -> { index, build }
        this.callbacks = new Map(); // des.* function arguments, by id
        this.nextCallback = 1;
        this.pendingText = '';      // door_message's replacement line
        this.ended = false;         // the game has exited
        this.onExit = null;         // the engine's exit handler
        this.savedState = null;     // a resumed game's moduleState, by id
    }

    // A resumed Livesnap record decides which modules are on (the ones it
    // lists, by id) and what each has stored.
    resume(modules, moduleState) {
        const ids = new Set(modules.map((m) => m.id));
        this.enabled = this.modules.map((m) => ids.has(m.id));
        this.savedState = moduleState ?? {};
    }

    applyMods(value) {
        const ids = modsList(value);
        this.enabled = this.modules.map(() => false);
        const taken = new Map();
        for (const id of ids) {
            const i = this.modules.findIndex((m) => m.id === id);
            if (i < 0) continue; // "mods: no extension named ..." (not installed here)
            const branch = this.modules[i].replaces;
            if (branch && taken.has(branch)) continue;
            if (branch) taken.set(branch, i);
            this.enabled[i] = true;
        }
    }

    // At most one module per replaced branch: the first listed stays.
    keepOnePerBranch(preferred = []) {
        const taken = new Set();
        const order = [...preferred, ...this.modules.keys()];
        const keep = this.modules.map(() => false);
        for (const i of order) {
            if (!this.enabled[i] || keep[i]) continue;
            const branch = this.modules[i].replaces;
            if (branch && taken.has(branch)) continue;
            if (branch) taken.add(branch);
            keep[i] = true;
        }
        this.enabled = keep;
    }

    attach(M) {
        this.M = M;
    }

    // ── Called by the game (wasm/ext.c) ──

    count() {
        return this.modules.length;
    }

    // The selector's rows and the #version line (what: 0 name,
    // 1 description, 2 enabled, 3 the Extensions line).
    listing(i, what) {
        if (what === 3) {
            const on = this.modules.filter((_, k) => this.enabled[k]);
            return on.length ? `Extensions: ${on.map((m) => `${m.name} ${m.version}`).join(', ')}` : '';
        }
        const m = this.modules[i];
        return what === 0 ? m.name : what === 1 ? m.description : this.enabled[i] ? 'y' : 'n';
    }

    // The selector was accepted with these rows picked ("0,2,").
    select(picked) {
        const now = new Set(picked.split(',').filter(Boolean).map(Number));
        const newlyOn = [...now].filter((i) => !this.enabled[i]);
        this.enabled = this.modules.map((_, i) => now.has(i));
        this.keepOnePerBranch(newlyOn);
    }

    // The ids of the enabled modules, as the `mods` option reports them.
    modsValue() {
        const on = this.modules.filter((_, i) => this.enabled[i]).map((m) => m.id);
        return on.length ? on.join(' ') : 'none';
    }

    enabledRecords() {
        return this.modules.filter((_, i) => this.enabled[i]);
    }

    // The game calls the four functions below through Asyncify (EM_ASYNC_JS)
    // and only pauses once the call has returned a promise; module code that
    // runs before then would find the game's stack still live.  Each one
    // first lets that pause happen.
    async settle() {
        await null;
    }

    // Import and install the enabled modules (newgame, before the dungeon).
    async load() {
        await this.settle();
        const stamp = `game-${++gamesLoaded}`;
        for (const [index, mod] of this.modules.entries()) {
            if (!this.enabled[index]) continue;
            const exports = await import(moduleUrls(mod, stamp));
            if (typeof exports.install !== 'function') refuse(mod.id, 'it has no install(api)');
            this.loaded.push({ mod, index, exports });
        }
        for (const entry of this.loaded) this.declareBranch(entry);
        for (const entry of this.loaded) {
            const { mod, index, exports } = entry;
            this.writeState(index, this.savedState?.[mod.id] ?? { __host_enabled: true });
            entry.api = this.makeApi(entry);
            exports.install(entry.api);
        }
        for (const entry of this.loaded) this.declareObjects(entry);
        for (const entry of this.loaded) this.declareMonsters(entry);
        for (const entry of this.loaded) this.declareArtifacts(entry);
        return 0;
    }

    // A branch level's builder, in place of its .lua script.
    async build(levelId) {
        await this.settle();
        const builder = this.builders.get(levelId);
        if (!builder) return 0;
        const entry = this.loaded.find((e) => e.index === builder.index);
        this.building = true;
        try {
            await builder.build(entry.api);
        } catch (e) {
            console.error(`extension level ${levelId}:`, e);
            return -1;
        } finally {
            this.building = false;
        }
        return 1;
    }

    // A function given to des.* (contents, inventory), now called by Lua.
    async callback(id) {
        await this.settle();
        const cb = this.callbacks.get(id);
        if (!cb) return -1;
        this.M._ext_callback_subject(cb.kind);
        const subject = JSON.parse(this.M.UTF8ToString(this.M._ext_json()));
        try {
            await cb.fn(subject);
        } catch (e) {
            console.error('extension des callback:', e);
            return -1;
        }
        return 0;
    }

    // The listeners for `event`, each with its own copy of the payload.
    async dispatch(event, payloadText) {
        await this.settle();
        const listeners = this.listeners.get(event) ?? [];
        const how = event === 'object_used' ? JSON.parse(payloadText).how : null;
        for (const { callback } of listeners) {
            const payload = JSON.parse(payloadText);
            let answer;
            try {
                answer = await callback(payload);
            } catch (e) {
                console.error(`extension ${event} listener:`, e);
                continue;
            }
            if (STOP_AT_FALSE.includes(event)) {
                if (answer === false) return FALSE;
                if (event === 'cmd_before' && answer === 'handled') return HANDLED;
            } else if (event === 'object_used') {
                if (how === 'loot' || how === 'broken') continue;
                if (answer === true) return TRUE;
                if (answer === 'used_up' && how !== 'read') return USED_UP;
                if (answer === 'used_up') return USED_UP;
            } else if (STOP_AT_TRUE.includes(event)) {
                if (answer === true) return TRUE;
            } else if (STOP_AT_TEXT.includes(event)) {
                if (typeof answer === 'string' && answer.length) {
                    this.pendingText = answer;
                    return TEXT;
                }
            }
        }
        return PASS;
    }

    // Small questions the game asks of module state.
    query(what, x, y) {
        if (what === 'text') return this.pendingText;
        if (what === 'reflections') { // a resumed level's overlays
            const level = this.currentLevel();
            const key = level?.def.reflectionState;
            const list = key ? this.readState(level.index)[key] : null;
            return JSON.stringify(Array.isArray(list) ? list : []);
        }
        if (what === 'float') {
            const level = this.currentLevel();
            const key = level?.def.floatState;
            if (!key) return 'n';
            const at = this.readState(level.index)[key];
            return Array.isArray(at) && at[0] === x && at[1] === y ? 'y' : 'n';
        }
        return '';
    }

    // The branch level the hero is on: { index (module), def }.
    currentLevel() {
        const id = this.M.UTF8ToString(this.M._ext_op_level());
        if (!id) return null;
        for (const entry of this.loaded) {
            const def = entry.exports.definition?.levels?.find((l) => l.id === id);
            if (def) return { index: entry.index, def };
        }
        return null;
    }

    // ── Memory and calls into the game ──

    // A C string the game frees.
    cString(s) {
        const bytes = new TextEncoder().encode(String(s ?? ''));
        const ptr = this.M._malloc(bytes.length + 1);
        this.M.HEAPU8.set(bytes, ptr);
        this.M.HEAPU8[ptr + bytes.length] = 0;
        return ptr;
    }

    json() {
        return JSON.parse(this.M.UTF8ToString(this.M._ext_json()));
    }

    text(ptr) {
        return this.M.UTF8ToString(ptr);
    }

    // Call an export that may read keys (print with --More--, ask): the game
    // can pause inside it while the hook that called it stays paused too.
    // Asyncify keeps one paused stack (currData); this one is put aside and
    // restored, and a nested pause is awaited.
    async call(fn, ...args) {
        const M = this.M;
        const owned = [];
        const cargs = args.map((a) => {
            if (typeof a === 'string') {
                const p = this.cString(a);
                owned.push(p);
                return p;
            }
            return a == null ? 0 : Number(a);
        });
        const outer = M.Asyncify.currData;
        M.Asyncify.currData = null;
        let result, failure = null;
        try {
            result = M[`_${fn}`](...cargs);
            if (M.Asyncify.currData) result = await M.Asyncify.whenDone();
        } catch (e) {
            failure = e;
        }
        // The game may have ended inside this call (the hero died, say).
        // Emscripten does not report that exit while the hook's own stack
        // is paused, so tell the engine here; the hook that made this
        // call must never resume the finished game.
        if (this.ended || failure?.name === 'ExitStatus' || M._ext_op_exiting()) {
            this.ended = true;
            this.onExit?.();
            await new Promise(() => {});
        }
        M.Asyncify.currData = outer;
        for (const p of owned) M._free(p);
        if (failure) throw failure;
        return result;
    }

    // A synchronous export with string arguments; the result as given.
    now(fn, ...args) {
        const owned = [];
        const cargs = args.map((a) => {
            if (typeof a === 'string') {
                const p = this.cString(a);
                owned.push(p);
                return p;
            }
            return a == null ? 0 : Number(a);
        });
        try {
            return this.M[`_${fn}`](...cargs);
        } finally {
            for (const p of owned) this.M._free(p);
        }
    }

    // ── Module state (api.state), kept in game memory by wasm/ext.c ──

    readState(index) {
        return JSON.parse(this.M.UTF8ToString(this.M._ext_state_get(index)));
    }

    writeState(index, map) {
        this.now('ext_state_put', index, JSON.stringify(map));
    }

    // ── Declarations ──

    declareBranch({ mod, index, exports }) {
        const def = exports.definition;
        if (!def) return;
        if (def.nativeRole !== mod.replaces) refuse(mod.id, 'definition.nativeRole differs from module.json replaces');
        if (!Array.isArray(def.levels) || def.levels.length < 1 || def.levels.length > 5)
            refuse(mod.id, 'a Sokoban replacement has one to five levels');
        this.now('ext_set_branch', index, def.displayName, def.rulesName ?? '');
        for (const level of def.levels) {
            this.now('ext_add_branch_level', level.id, level.displayName ?? level.id);
            this.builders.set(level.id, { index, build: level.build });
        }
    }

    declareObjects({ mod, index, exports }) {
        for (const spec of exports.content?.objects ?? []) {
            const like = this.now('ext_find_native_object', spec.like);
            if (like < 0) refuse(mod.id, `no object type '${spec.like}'`);
            const material = spec.material === undefined ? -1 : MATERIALS.indexOf(spec.material);
            const otyp = this.now('ext_add_object', index, spec.id, like,
                spec.name ?? spec.id.split(':')[1].replace(/_/g, ' '),
                spec.weight ?? -1, spec.cost ?? -1, material, spec.invokable ? 1 : 0,
                spec.fixed ?? '', spec.holds === false ? 0 : 1);
            if (otyp < 0) refuse(mod.id, `cannot add object ${spec.id}`);
        }
    }

    declareMonsters({ mod, index, exports }) {
        for (const spec of exports.content?.monsters ?? []) {
            const like = this.now('ext_find_native_monster', spec.like);
            if (like < 0) refuse(mod.id, `no monster type '${spec.like}'`);
            let attacks = 0;
            if (spec.attacks) {
                attacks = this.M._malloc(6 * 4 * 4);
                const view = new Int32Array(this.M.HEAPU8.buffer, attacks, 24);
                view.fill(0);
                spec.attacks.forEach((a, i) => {
                    view.set([ATTACK_TYPES[a.type], DAMAGE_TYPES[a.damage ?? 'physical'],
                        a.dice, a.sides], 4 * i);
                });
            }
            const resists = spec.resistances
                ? spec.resistances.reduce((mask, r) => mask | RESISTANCES[r], 0) : -1;
            const flag = (v) => (v === undefined ? -1 : v ? 1 : 0);
            const mndx = this.now('ext_add_monster', index, spec.id, like,
                spec.name ?? spec.id.split(':')[1].replace(/_/g, ' '),
                spec.level ?? -1, spec.speed ?? -1, spec.ac ?? -99, spec.magic_resistance ?? -1,
                spec.alignment ?? -99, spec.weight ?? -1, spec.nutrition ?? -1,
                flag(spec.flying), flag(spec.breathless), flag(spec.no_corpse),
                spec.diet === undefined ? -1 : DIETS[spec.diet], resists, spec.killer ?? '',
                spec.sound === undefined ? -1 : SOUNDS[spec.sound],
                spec.color === undefined ? -1 : COLORS[spec.color], attacks);
            if (attacks) this.M._free(attacks);
            if (mndx < 0) refuse(mod.id, `cannot add monster ${spec.id}`);
        }
    }

    declareArtifacts({ mod, index, exports }) {
        for (const spec of exports.content?.artifacts ?? []) {
            const otyp = this.now('ext_object_index', spec.object);
            if (otyp < 0) refuse(mod.id, `artifact ${spec.id}: no object ${spec.object}`);
            if (this.now('ext_add_artifact', index, spec.id, otyp, spec.name, spec.cost ?? -1,
                spec.identified ? 1 : 0) < 0) refuse(mod.id, `cannot add artifact ${spec.id}`);
        }
    }

    // ── The api a module sees ──

    makeApi(entry) {
        const host = this;
        const { mod, index } = entry;
        const json = () => host.json();
        const viewOf = (ptr) => JSON.parse(host.text(ptr));
        const lua = (value, key) => host.luaValue(value, key);
        const des = (name, kind = 0) => async (...args) => {
            const code = `return des.${name}(${args.map((a) => lua(a)).join(', ')})`;
            if (await host.call('ext_op_des', code, kind) < 0)
                throw new Error(`des.${name} failed`);
            return json();
        };
        const api = {
            on(event, callback) {
                if (!EVENTS.has(event)) throw new TypeError(`unknown event '${event}'`);
                if (typeof callback !== 'function') throw new TypeError('a listener must be a function');
                if (!host.listeners.has(event)) host.listeners.set(event, []);
                host.listeners.get(event).push({ index, callback });
                host.now('ext_listen', event);
            },
            state: {
                get(key) {
                    const value = host.readState(index)[key];
                    return value === undefined ? undefined : JSON.parse(JSON.stringify(value));
                },
                set(key, value) {
                    const map = host.readState(index);
                    const text = JSON.stringify(value === undefined ? null : value);
                    if (text === undefined) throw new SyntaxError('api.state.set: no JSON value');
                    map[key] = JSON.parse(text);
                    host.writeState(index, map);
                },
            },
            rn2: (n) => host.now('ext_op_rn2', n),
            displayRn2: (n) => host.now('ext_op_display_rn2', n),
            moves: () => host.now('ext_op_moves'),
            hero: (oid) => viewOf(host.now('ext_op_hero', oid ?? 0)),
            monsters: () => viewOf(host.now('ext_op_monsters')),
            objects_at: (x, y) => (Number.isInteger(x) && Number.isInteger(y)
                ? viewOf(host.now('ext_op_objects_at', x, y)) : []),
            monsterAt: (x, y) => viewOf(host.now('ext_op_monster_at', x, y)),
            pline: async (text) => { await host.call('ext_op_pline', String(text)); },
            yn: async (question) => String.fromCharCode(await host.call('ext_op_yn', String(question))) === 'y' ? 'y' : 'n',
            passage: async (text) => { await host.call('ext_op_passage', passageLines(text)); },
            createObject: async (spec, x, y) => {
                const at = x !== undefined || y !== undefined;
                if (at && !(Number.isInteger(x) && Number.isInteger(y))) throw new TypeError('api.createObject: integer square');
                const r = await host.call('ext_op_create_object', String(spec.id), spec.artifact ?? '',
                    spec.quantity ?? 0, spec.spe ?? -1000, BUC[spec.buc] ?? 2, x ?? 0, y ?? 0, at ? 1 : 0);
                if (r < 0) throw new TypeError(`api.createObject: unknown ${spec.artifact ? 'artifact' : 'object'}`);
                return json();
            },
            setLock: async (oid, lock, known) => {
                const locks = { locked: 0, unlocked: 1, broken: 2 };
                if (!(lock in locks)) throw new TypeError('api.setLock: locked, unlocked or broken');
                if (known != null && typeof known !== 'boolean') throw new TypeError('api.setLock: known is boolean');
                return await host.call('ext_op_set_lock', oid, locks[lock], known == null ? -1 : known ? 1 : 0) !== 0;
            },
            markPrize: (oid) => host.now('ext_op_mark_prize', oid) !== 0,
            consume: async (oid) => await host.call('ext_op_consume', oid) !== 0,
            step: async (mid, x, y) => await host.call('ext_op_step', mid, x, y) !== 0,
            shove: async (mid, x, y) => await host.call('ext_op_shove', mid, x, y) !== 0,
            moveObject: async (oid, x, y) => await host.call('ext_op_move_object', oid, x, y) !== 0,
            sendObject: async (oid, levelId) => {
                const r = await host.call('ext_op_send_object', oid, String(levelId));
                if (r < 0) throw new TypeError(`api.sendObject: no level '${levelId}' in the branch`);
                return r !== 0;
            },
            hurtle: async (dx, dy, distance) => { await host.call('ext_op_hurtle', dx, dy, distance); },
            teleport: async (x, y) => {
                if (x === undefined && y === undefined) return await host.call('ext_op_teleport', 0, 0, 0) !== 0;
                if (!Number.isInteger(x) || !Number.isInteger(y) || x < 1 || x > 79 || y < 0 || y > 20)
                    throw new TypeError('api.teleport: a square on the map');
                return await host.call('ext_op_teleport', 1, x, y) !== 0;
            },
            transfer: async (levelId, message, at) => {
                if (typeof message !== 'string') throw new TypeError('api.transfer: message is a string');
                if (at !== undefined && !(Array.isArray(at) && at.length === 2 && at.every(Number.isInteger)))
                    throw new TypeError('api.transfer: at is [x, y]');
                const r = await host.call('ext_op_transfer', String(levelId), message, at ? 1 : 0,
                    at?.[0] ?? 0, at?.[1] ?? 0);
                if (r < 0) throw new TypeError(`api.transfer: cannot go to '${levelId}'`);
                return r !== 0;
            },
            map: {
                getmap: (x, y) => viewOf(host.now('ext_op_getmap', x, y)),
                canSee: async (x, y) => host.now('ext_op_can_see', x, y) !== 0,
                isLit: (x, y) => host.now('ext_op_is_lit', x, y) !== 0,
                reveal: async (x1, y1, x2, y2) => {
                    if (![x1, y1, x2, y2].every(Number.isInteger) || x1 > x2 || y1 > y2)
                        throw new TypeError('api.map.reveal: a rectangle');
                    await host.call('ext_op_reveal', x1, y1, x2, y2);
                },
                setDescription: async (x, y, text, color, glyph) => {
                    if (text === null && (color != null || glyph != null))
                        throw new TypeError('api.map.setDescription: clearing takes no color or glyph');
                    return await host.call('ext_op_set_description', x, y, text ?? null,
                        host.symbol(glyph), host.color(color)) !== 0;
                },
                setStructure: async (x, y, kind) => {
                    const kinds = ['vertical wall', 'horizontal wall', 'iron bars', 'secret door',
                        'closed door', 'locked door', 'open door'];
                    if (!kinds.includes(kind)) throw new TypeError(`api.map.setStructure: no kind '${kind}'`);
                    return await host.call('ext_op_set_structure', x, y, kinds.indexOf(kind)) !== 0;
                },
                setTerrain: async (x, y, kind) => {
                    const kinds = ['floor', 'pool', 'moat'];
                    if (!kinds.includes(kind)) throw new TypeError(`api.map.setTerrain: no kind '${kind}'`);
                    return await host.call('ext_op_set_terrain', x, y, kinds.indexOf(kind)) !== 0;
                },
                reflect: async (sx, sy, tx, ty) => {
                    for (const v of [sx, sy, tx, ty]) if (!Number.isInteger(v)) throw new TypeError('api.map.reflect: integer squares');
                    return await host.call('ext_op_reflect', sx, sy, tx, ty) !== 0;
                },
                unreflect: async (tx, ty) => await host.call('ext_op_unreflect', tx, ty) !== 0,
                permuteRectangles: (rects, order, options) => host.permute(rects, order, options),
            },
            monster: {
                current: (mid) => viewOf(host.now('ext_op_monster_current', mid)),
                name: async (mid, text) => await host.call('ext_op_monster_name', mid, String(text ?? '')) !== 0,
                create: async (spec, x, y) => {
                    const peaceful = spec.peaceful === undefined ? -1 : spec.peaceful ? 1 : 0;
                    if (await host.call('ext_op_monster_create', String(spec.id), peaceful,
                        spec.tame ? 1 : 0, x, y) < 0)
                        throw new TypeError(`api.monster.create: not a module monster '${spec.id}'`);
                    const made = json();
                    if (made) for (const item of spec.inventory ?? [])
                        await host.call('ext_op_monster_give', made.mid, String(item.id), item.quantity ?? 0,
                            item.spe ?? -1000, BUC[item.buc] ?? 2);
                    return made;
                },
                remove: async (mid, drop) => await host.call('ext_op_monster_remove', mid, drop === true ? 1 : 0) !== 0,
                inventory: (mid) => viewOf(host.now('ext_op_monster_inventory', mid)),
                stow: async (mid, oid, containerOid) =>
                    await host.call('ext_op_monster_stow', mid, oid, containerOid) !== 0,
                take: async (mid, oid) => await host.call('ext_op_monster_take', mid, oid) !== 0,
                anger: async (mid) => await host.call('ext_op_monster_anger', mid) !== 0,
                flee: async (mid, turns) => {
                    if (!Number.isInteger(turns) || turns < 1 || turns > 127) throw new TypeError('api.monster.flee: 1 to 127 turns');
                    return await host.call('ext_op_monster_flee', mid, turns) !== 0;
                },
                transfer: async (mid, levelId, x, y) => {
                    const r = await host.call('ext_op_monster_transfer', mid, String(levelId),
                        Number.isInteger(x) ? x : -1, Number.isInteger(y) ? y : -1);
                    if (r < 0) throw new TypeError(`api.monster.transfer: cannot go to '${levelId}'`);
                    return r !== 0;
                },
            },
            des: {
                door: des('door'), engraving: des('engraving'),
                // One zone per row of the region, as the reference host keeps
                // them (Livesnap writes the chain): the bottom row first, so
                // the chain, which grows at its head, reads top to bottom.
                exclusion: async (spec) => {
                    const [x1, y1, x2, y2] = Array.isArray(spec?.region) ? spec.region : [];
                    if (!Number.isInteger(y1) || !Number.isInteger(y2)) return des('exclusion')(spec);
                    for (let y = y2; y >= y1; y--) await des('exclusion')({ ...spec, region: [x1, y, x2, y] });
                },
                feature: des('feature'), ladder: des('ladder'), level_flags: des('level_flags'),
                level_init: des('level_init'), levregion: des('levregion'), map: des('map'),
                monster: des('monster', 2), non_diggable: des('non_diggable'),
                non_passwall: des('non_passwall'), object: des('object', 1),
                region: des('region'), stair: des('stair'),
                teleport_region: des('teleport_region'), terrain: des('terrain'),
                trap: des('trap'),
                map_description: async ({ x, y, text, glyph, color }) => {
                    if (host.now('ext_op_des_description', x, y, text, host.symbol(glyph),
                        host.color(color)) < 0)
                        throw new Error(`map_description: (${x}, ${y}) already has one`);
                },
            },
            selection: {
                area: (x1, y1, x2, y2) => ({ [SELECTION]: `selection.area(${x1}, ${y1}, ${x2}, ${y2})` }),
            },
        };
        return api;
    }

    // api.map.permuteRectangles: rectangle i moves to where rectangle
    // order[i] - 1 is (1-based order).
    async permute(rects, order, options = {}) {
        const n = rects.length;
        const bad = (why) => { throw new TypeError(`api.map.permuteRectangles: ${why}`); };
        if (!Array.isArray(rects) || n < 1 || !Array.isArray(order) || order.length !== n) bad('rectangles and order');
        const { width, height } = rects[0];
        for (const r of rects) {
            if (!r || Object.keys(r).sort().join() !== 'height,width,x,y') bad('each rectangle is { x, y, width, height }');
            if (r.width !== width || r.height !== height) bad('rectangles of equal size');
            if (r.x < 1 || r.y < 0 || r.x + r.width > 80 || r.y + r.height > 21 || r.width < 1 || r.height < 1) bad('rectangles on the map');
        }
        if ([...order].sort((a, b) => a - b).some((v, i) => v !== i + 1)) bad('order is a permutation of 1..n');
        const keys = Object.keys(options);
        let step = 0, weights = [];
        if (keys.length === 1 && keys[0] === 'animationStep' && Number.isInteger(options.animationStep)
            && options.animationStep >= 1 && options.animationStep <= 79) step = options.animationStep;
        else if (keys.length === 1 && keys[0] === 'animationWeights' && Array.isArray(options.animationWeights)
            && options.animationWeights.length >= 1 && options.animationWeights.length <= 80
            && options.animationWeights.every((w) => Number.isInteger(w) && w >= 1 && w <= 79)) weights = options.animationWeights;
        else if (keys.length === 0) step = 1;
        else bad('options are { animationStep } or { animationWeights }');
        const M = this.M;
        const ints = (list) => {
            const p = M._malloc(4 * Math.max(1, list.length));
            new Int32Array(M.HEAPU8.buffer, p, list.length).set(list);
            return p;
        };
        const pr = ints(rects.flatMap((r) => [r.x, r.y, r.width, r.height]));
        const po = ints(order), pw = ints(weights);
        try {
            const reason = await this.call('ext_op_permute', n, pr, po, step, weights.length, pw);
            const reasons = [null, 'split_room', 'split_arrival', 'split_worm', 'split_trap', 'split_pit', 'split_drawbridge'];
            return reason ? { ok: false, reason: reasons[reason] } : { ok: true };
        } finally {
            M._free(pr), M._free(po), M._free(pw);
        }
    }

    // A map_description glyph: a defsyms name ("S_tree") or one character.
    symbol(glyph) {
        if (glyph == null) return 0;
        if (glyph.length === 1) return -glyph.charCodeAt(0);
        const i = this.now('ext_defsym_index', glyph);
        if (i < 0) throw new TypeError(`unknown map symbol '${glyph}'`);
        return i + 1;
    }

    color(name) {
        if (name == null) return 8; // NO_COLOR: the background's own
        if (!(name in COLORS)) throw new TypeError(`unknown color '${name}'`);
        return COLORS[name];
    }

    // A JavaScript value as Lua text for des.*; functions become callbacks.
    luaValue(value, key) {
        if (value === null || value === undefined) return 'nil';
        if (typeof value === 'string') return luaString(value);
        if (typeof value === 'number') return String(value);
        if (typeof value === 'boolean') return value ? 'true' : 'false';
        if (typeof value === 'function') {
            const id = this.nextCallback++;
            this.callbacks.set(id, { fn: value, kind: key === 'inventory' ? 2 : 1 });
            return `function() __ext_cb(${id}) end`;
        }
        if (value[SELECTION]) return value[SELECTION];
        if (Array.isArray(value)) return `{ ${value.map((v) => this.luaValue(v)).join(', ')} }`;
        const fields = Object.entries(value).filter(([, v]) => v !== undefined)
            .map(([k, v]) => `[${luaString(k)}] = ${this.luaValue(v, k)}`);
        return `{ ${fields.join(', ')} }`;
    }
}

// api.passage's lines: as read_tribute() shows a novel's passage.
function passageLines(text) {
    if (typeof text !== 'string' || text.length > 65536 || !/^[ -~\n]*$/.test(text))
        throw new TypeError('api.passage: printable ASCII and newlines, at most 65536 bytes');
    const lines = [];
    for (let line of text.replace(/\n$/, '').split('\n')) {
        while (line.length > 76) {
            const cut = line.lastIndexOf(' ', 76);
            if (cut > 0) {
                lines.push(line.slice(0, cut));
                line = line.slice(cut + 1);
            } else {
                lines.push(line.slice(0, 76));
                line = line.slice(76);
            }
        }
        lines.push(line);
    }
    return lines.join('\n');
}
