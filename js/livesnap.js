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
