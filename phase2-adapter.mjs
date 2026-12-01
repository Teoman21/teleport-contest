// phase2-adapter.mjs — the Phase II judge's entry point (phase2/README.md).
//
// The judge drives one game at a time:
//
//   const { session, observation } = await createSession(config, { storage });
//   for (const key of keys) observation = await session.step(key);
//   const record = await session.exportLivesnap();   // at a command boundary
//   await session.close();
//
// Each game is the compiled reference NetHack, run by js/engine.js.

import { NethackEngine } from './js/engine.js';

function openSession(engine) {
    return {
        step: (key) => engine.step(key),
        exportLivesnap: async () => {
            throw new Error('Livesnap export is not implemented yet');
        },
        close: async () => engine.close(),
    };
}

export async function createSession(config, context = {}) {
    const engine = new NethackEngine(config, { storage: context.storage ?? null });
    const observation = await engine.start();
    return { session: openSession(engine), observation };
}

export async function importLivesnap(_record, _config, _context = {}) {
    throw new Error('Livesnap import is not implemented yet');
}
