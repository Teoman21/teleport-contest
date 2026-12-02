// phase2-adapter.mjs — the Phase II judge's entry point (phase2/README.md).
//
// The judge drives one game at a time:
//
//   const { session, observation } = await createSession(config, { storage });
//   for (const key of keys) observation = await session.step(key);
//   const record = await session.exportLivesnap();   // at a command boundary
//   await session.close();
//   ({ session, observation } = await importLivesnap(record, config, { storage }));
//
// Each game is the compiled reference NetHack, run by js/engine.js, with
// undo and redo (js/undo.js) between the player and the game.  Where each
// Phase II feature lives:
//
//   Base       js/nethack-c.js: NetHack's C (the reference checkpoint,
//              with the recorder's patches) compiled to plain JavaScript
//              by wasm/build.sh; js/engine.js feeds it keys and turns its
//              screen frames and PRNG log into observations.
//   Undo       js/undo.js: a history point is the engine's memory and
//              files at a command boundary; undo and redo write back the
//              4 KB pages a move changed, so nothing is replayed.
//   Livesnap   js/livesnap.js, with the C that reads and writes NetHack's
//              structures (wasm/livesnap.c, wasm/livesnap-import.c).
//   Extension  js/extensions.js (module loading, the api, listeners), with
//              its C side wasm/ext.c and hooks at the C sites API.md names.

import { NethackEngine } from './js/engine.js';
import { UndoSession } from './js/undo.js';
import { exportSession, recordForImport, resumeConfig, resumeModules } from './js/livesnap.js';

function openSession(engine, undo) {
    return {
        step: (key) => undo.step(key),
        exportLivesnap: async () => exportSession(engine),
        close: async () => engine.close(),
    };
}

export async function createSession(config, context = {}) {
    const engine = new NethackEngine(config, { storage: context.storage ?? null });
    const undo = new UndoSession(engine, { historyLimit: config.historyLimit });
    const observation = undo.begin(await engine.start());
    return { session: openSession(engine, undo), observation };
}

// A game resumed from a Livesnap record: no PRNG calls, no animation, and a
// fresh undo history at the restored boundary.
export async function importLivesnap(record, config, context = {}) {
    const engine = new NethackEngine(resumeConfig(record, config),
        { storage: context.storage ?? null, livesnap: await recordForImport(record) });
    const { modules, moduleState } = resumeModules(record);
    engine.extensions.resume(modules, moduleState);
    const undo = new UndoSession(engine, { historyLimit: config?.historyLimit });
    const observation = undo.begin({ ...(await engine.start()), rng: [], animationFrames: [] });
    return { session: openSession(engine, undo), observation };
}
