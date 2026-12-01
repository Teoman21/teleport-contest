#!/usr/bin/env node
// phase2-local-score.mjs — Score phase2-adapter.mjs against sessions
// recorded with the local Phase II C recorder (scripts/phase2-local-sessions.mjs).
//
// Each segment is played through the adapter as the judge plays a Base
// game: createSession(config, { storage }), then session.step(key) for
// every key, with one storage handle shared by the segments of a session.
// Observation i is compared with recorded step i: the screen (every cell
// and the cursor), its animation frames, and its gameplay PRNG calls.
//
// Usage:
//   node scripts/phase2-local-score.mjs [dir-or-files...]   # default tests/phase2-sessions

import { readFileSync, readdirSync, statSync } from 'node:fs';
import { join, resolve, dirname, basename } from 'node:path';
import { fileURLToPath } from 'node:url';
import { isDeepStrictEqual } from 'node:util';
import { createSession } from '../phase2-adapter.mjs';
import { decodeFrame } from '../js/screen.js';

const ROOT = resolve(dirname(fileURLToPath(import.meta.url)), '..');

function sessionFiles(args) {
    const targets = args.length ? args : [join(ROOT, 'tests', 'phase2-sessions')];
    return targets.flatMap((t) => (statSync(t).isDirectory()
        ? readdirSync(t).filter((f) => f.endsWith('.session.json')).sort().map((f) => join(t, f))
        : [t]));
}

function memoryStorage() {
    const values = new Map();
    return {
        getItem: (k) => (values.has(k) ? values.get(k) : null),
        setItem: (k, v) => values.set(k, String(v)),
        removeItem: (k) => values.delete(k),
        key: (i) => [...values.keys()][i] ?? null,
        get length() { return values.size; },
    };
}

// The recorder stores a screen as the captured text with runs of five or
// more spaces written as ESC[nC; cursor as [col, row, 1].
function recordedScreen(step) {
    const text = (step.screen || '').replace(/\x1b\[(\d+)C/g, (_, n) => ' '.repeat(Number(n)));
    return decodeFrame(text, step.cursor[0], step.cursor[1]);
}

// Recorded PRNG lines read "rn2(12)=2 @ caller(file.c:123)"; keep the
// gameplay calls (not the display PRNG's "~drn2", not Lua context lines).
function recordedRng(step) {
    const out = [];
    for (const line of step.rng || []) {
        const call = String(line).replace(/ @ .*$/, '');
        if (/^(?:rn2|rnd|rn1|rnl|rne|rnz|d)\(-?\d+(?:,-?\d+)?\)=-?\d+$/.test(call)) out.push(call);
    }
    return out;
}

function launchConfig(seg) {
    const config = { seed: seg.seed, datetime: seg.datetime, tzOffset: seg.tzOffset ?? 0, nethackrc: seg.nethackrc };
    for (const k of ['unix_username', 'configfile_path']) if (typeof seg[k] === 'string') config[k] = seg[k];
    return config;
}

async function scoreSession(file) {
    const doc = JSON.parse(readFileSync(file, 'utf8'));
    const storage = memoryStorage();
    const result = { name: basename(file, '.session.json'), screens: 0, matched: 0, rngSteps: 0, rngMatched: 0, firstBad: null };
    for (const [segIndex, seg] of (doc.segments || []).entries()) {
        const steps = seg.steps || [];
        const { session, observation } = await createSession(launchConfig(seg), { storage });
        const observations = [observation];
        for (const key of [...(seg.moves || '')].slice(0, Math.max(0, steps.length - 1))) {
            observations.push(await session.step(key));
        }
        await session.close();
        steps.forEach((step, i) => {
            const obs = observations[i];
            const want = [...(step.animation_frames || []).map(recordedScreen), recordedScreen(step)];
            const got = obs ? [...obs.animationFrames, obs.screen] : [];
            want.forEach((screen, j) => {
                result.screens++;
                if (isDeepStrictEqual(got[j], screen)) result.matched++;
                else result.firstBad ??= { segment: segIndex, step: i, frame: j, got: got[j], want: screen };
            });
            result.rngSteps++;
            if (obs && isDeepStrictEqual(obs.rng, recordedRng(step))) result.rngMatched++;
            else result.firstBad ??= { segment: segIndex, step: i, rng: true, got: obs?.rng, want: recordedRng(step) };
        });
    }
    return result;
}

function describe(bad) {
    if (bad.rng) {
        const i = (bad.got || []).findIndex((c, k) => c !== bad.want[k]);
        return `PRNG at segment ${bad.segment} step ${bad.step}: call ${i} got ${bad.got?.[i]} want ${bad.want[i]} (${bad.got?.length} vs ${bad.want.length})`;
    }
    const lines = [`screen at segment ${bad.segment} step ${bad.step} frame ${bad.frame}`];
    if (!bad.got) return lines[0] + ': missing';
    if (!isDeepStrictEqual(bad.got.cursor, bad.want.cursor)) {
        lines.push(`  cursor got ${JSON.stringify(bad.got.cursor)} want ${JSON.stringify(bad.want.cursor)}`);
    }
    for (let r = 0; r < 24; r++) {
        if (isDeepStrictEqual(bad.got.cells[r], bad.want.cells[r])) continue;
        const text = (cells) => cells.map((c) => c.ch).join('').trimEnd();
        lines.push(`  row ${r} got  ${JSON.stringify(text(bad.got.cells[r]))}`);
        lines.push(`  row ${r} want ${JSON.stringify(text(bad.want.cells[r]))}`);
    }
    return lines.join('\n');
}

const files = sessionFiles(process.argv.slice(2));
let screens = 0, matched = 0, passing = 0;
for (const file of files) {
    let r;
    try {
        r = await scoreSession(file);
    } catch (e) {
        console.log(`ERROR ${basename(file)}: ${e.stack || e}`);
        continue;
    }
    screens += r.screens;
    matched += r.matched;
    const ok = !r.firstBad;
    if (ok) passing++;
    console.log(`${ok ? 'PASS' : 'FAIL'} ${r.name}  screens ${r.matched}/${r.screens}  PRNG steps ${r.rngMatched}/${r.rngSteps}`);
    if (!ok) console.log('  ' + describe(r.firstBad).replace(/\n/g, '\n  '));
}
console.log(`\n${passing}/${files.length} sessions pass; screens ${matched}/${screens}`);
