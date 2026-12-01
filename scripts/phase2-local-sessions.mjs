#!/usr/bin/env node
// phase2-local-sessions.mjs — Record Base sessions with the local Phase II
// C recorder, to test phase2-adapter.mjs (scripts/phase2-local-score.mjs).
//
// The judge's Phase II sessions are private, and the kit's worked example
// has only a few screens of plain NetHack.  These reuse the varied recipes
// of scripts/local-sessions.mjs (every role and race, dates, large seeds,
// option sets, meta keys, wizard mode, save/restore/quit chains) with the
// Phase II launch fields: a fixed time zone (tzOffset, minutes west of
// UTC), the options file's path (configfile_path) and, for some, the
// account name (unix_username).
//
// Usage:
//   node scripts/phase2-local-sessions.mjs [outdir]   # default tests/phase2-sessions
//
// Env: NETHACK_BINARY / NETHACK_INSTALL as for scripts/record-session.mjs,
// built by nethack-c/build-recorder.sh (the Phase II reference checkpoint).
// RECORD_SESSION overrides the recorder harness script.

import { mkdirSync, writeFileSync, rmSync } from 'node:fs';
import { join, resolve, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';
import { execFileSync } from 'node:child_process';
import { tmpdir } from 'node:os';
import { recipes } from './local-sessions.mjs';

const ROOT = resolve(dirname(fileURLToPath(import.meta.url)), '..');
const OUT = resolve(process.argv[2] || join(ROOT, 'tests', 'phase2-sessions'));
const RECORDER = process.env.RECORD_SESSION || join(ROOT, 'scripts', 'record-session.mjs');

// Whole hours only: the recorder plays tzOffset as an Etc/GMT±N zone.
const TZ_OFFSETS = [0, 300, 240, -60, 480, -540, 600, 180, -300, 420];
const ACCOUNTS = [undefined, undefined, 'rodney', 'player', undefined, 'games'];

function main() {
    mkdirSync(OUT, { recursive: true });
    const work = join(tmpdir(), `phase2-sessions-${process.pid}`);
    // The recorder writes .nethackrc where configfile_path says, so it
    // must be a writable directory here; the path is part of the recording.
    const configfilePath = join(work, 'home', '.nethackrc');
    mkdirSync(join(work, 'home'), { recursive: true });
    const all = recipes();
    let failed = 0;
    all.forEach((rec, i) => {
        const name = rec.name.replace(/^local/, 'p2local');
        const recipePath = join(work, `${name}.recipe.json`);
        const outPath = join(OUT, `${name}.session.json`);
        const account = ACCOUNTS[i % ACCOUNTS.length];
        writeFileSync(recipePath, JSON.stringify({
            version: 5,
            source: 'local-recorder-phase2',
            segments: rec.segments.map((s) => ({
                ...s,
                tzOffset: TZ_OFFSETS[i % TZ_OFFSETS.length],
                configfile_path: configfilePath,
                ...(account ? { unix_username: account } : {}),
                steps: [],
            })),
        }));
        try {
            execFileSync(process.execPath, [RECORDER, recipePath, outPath], { stdio: ['ignore', 'ignore', 'pipe'] });
            process.stderr.write(`  recorded ${name}\n`);
        } catch (e) {
            failed++;
            process.stderr.write(`  FAILED ${name}: ${String(e.stderr || e.message).trim().split('\n').pop()}\n`);
        }
    });
    rmSync(work, { recursive: true, force: true });
    process.stderr.write(`${all.length - failed}/${all.length} recorded into ${OUT}\n`);
}

main();
