#!/usr/bin/env node
// Livesnap stress over the local Phase II sessions (tests/phase2-sessions).
//
// In each session, at a command boundary every `every` keys: export the
// game, import the record into a fresh engine, export again (it must be
// the same record, compared as the judge compares), check the resumed
// screen, then play the next `ahead` keys in the resumed game and in a
// replay of the original; every screen, animation frame and PRNG call
// must match.
//
//   node scripts/phase2-livesnap-stress.mjs [every=25] [ahead=30] [filter]

import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { pathToFileURL } from 'node:url';

const ROOT = path.resolve(path.dirname(new URL(import.meta.url).pathname), '..');
const KIT = path.join(ROOT, 'phase2');
const every = Number(process.argv[2] ?? 25);
const ahead = Number(process.argv[3] ?? 30);
const filter = process.argv[4] ?? '';

// The kit's semantic canonicalization, from run-example.mjs without main().
async function kitCanonical() {
    let src = fs.readFileSync(path.join(KIT, 'run-example.mjs'), 'utf8');
    src = src.slice(0, src.lastIndexOf('await main()'))
        .replaceAll("new URL('./", `new URL('${pathToFileURL(KIT).href}/`)
        .replace("const HERE = new URL('./', import.meta.url);", `const HERE = new URL('${pathToFileURL(KIT).href}/');`);
    const file = path.join(os.tmpdir(), `run-example-fns-${process.pid}.mjs`);
    fs.writeFileSync(file, `${src}\nexport { canonicalPortable };\n`);
    try {
        return (await import(pathToFileURL(file).href)).canonicalPortable;
    } finally {
        fs.unlinkSync(file);
    }
}

function memoryStorage() {
    const m = new Map();
    return {
        getItem: (k) => m.get(k) ?? null,
        setItem: (k, v) => m.set(k, String(v)),
        removeItem: (k) => m.delete(k),
        key: (i) => [...m.keys()][i] ?? null,
        get length() { return m.size; },
    };
}

const text = (screen) => screen.cells.map((row) => row.map((c) => c.ch).join('')).join('\n');
const shown = (obs) => [...obs.animationFrames, obs.screen].map(text).join('\f');

const canonicalPortable = await kitCanonical();
const schema = JSON.parse(fs.readFileSync(path.join(KIT, 'state/livesnap.schema.json'), 'utf8'));
const { createSession, importLivesnap } = await import(pathToFileURL(path.join(ROOT, 'phase2-adapter.mjs')).href);
const same = (a, b) => JSON.stringify(canonicalPortable(a, schema)) === JSON.stringify(canonicalPortable(b, schema));

let checks = 0, fails = 0;
const dir = path.join(ROOT, 'tests/phase2-sessions');
for (const file of fs.readdirSync(dir).filter((f) => f.includes(filter)).sort()) {
    const doc = JSON.parse(fs.readFileSync(path.join(dir, file), 'utf8'));
    for (const seg of doc.segments) {
        const config = { seed: seg.seed, datetime: seg.datetime, tzOffset: seg.tzOffset ?? 0, nethackrc: seg.nethackrc };
        for (const k of ['unix_username', 'configfile_path']) if (typeof seg[k] === 'string') config[k] = seg[k];
        const keys = [...(seg.moves || '')].slice(0, Math.max(0, (seg.steps || []).length - 1));
        const game = await createSession(config, { storage: memoryStorage() });
        let obs = game.observation, last = -every;
        for (let i = 0; i < keys.length; i++) {
            if (obs.phase === 'command' && i - last >= every && i + 3 < keys.length) {
                last = i;
                checks++;
                const record = await game.session.exportLivesnap();
                const resumed = await importLivesnap(structuredClone(record), config, { storage: memoryStorage() });
                let why = '';
                if (!same(await resumed.session.exportLivesnap(), record)) why = 'the reloaded export differs';
                else if (text(resumed.observation.screen) !== text(obs.screen)) why = 'the resumed screen differs';
                const replay = await createSession(config, { storage: memoryStorage() });
                for (let j = 0; j < i; j++) await replay.session.step(keys[j]);
                for (let j = i; j < Math.min(keys.length, i + ahead) && !why; j++) {
                    const a = await replay.session.step(keys[j]), b = await resumed.session.step(keys[j]);
                    if (shown(a) !== shown(b)) why = `play differs at key ${j} ${JSON.stringify(keys[j])} (screen)`;
                    else if (JSON.stringify(a.rng) !== JSON.stringify(b.rng)) why = `play differs at key ${j} ${JSON.stringify(keys[j])} (PRNG)`;
                }
                await resumed.session.close();
                await replay.session.close();
                if (why) {
                    fails++;
                    console.log(`FAIL ${file} at key ${i}: ${why}`);
                }
            }
            obs = await game.session.step(keys[i]);
        }
        await game.session.close();
    }
}
console.log(`${checks - fails}/${checks} checkpoints reload and play on identically`);
process.exitCode = fails ? 1 : 0;
