// engine.js — run the compiled NetHack one key at a time.
//
// wasm2js/nethack-c.js is the reference NetHack C (with the contest's recorder
// patches) compiled to plain JavaScript by c/build.sh, with Asyncify:
// whenever the game reads a key it pauses, and resumes when it is handed
// one.  NethackEngine starts that game in the environment the C recorder
// gives it (scripts/record-session.mjs) and turns what happens between two
// key reads into one Phase II observation (phase2/README.md):
//
//   phase            'command' if the game is waiting for the first key of
//                    a new command (cmd.c's parse() flags that read),
//                    'prompt' for any other key read, 'terminal' once the
//                    game has ended or been saved
//   turn             the turn counter when the game paused
//   screen           the settled screen at the key read
//   rng              the PRNG calls made since the previous observation
//   animationFrames  the screens drawn at delay_output() on the way
//
// The phase2-adapter.mjs entry point and the browser page (js/play.js)
// both drive the game through this class.

import createNetHack from '../wasm2js/nethack-c.js';
import { decodeFrame } from './screen.js';
import { ExtensionHost } from './extensions.js';

export const HACKDIR = '/nh';               // the game's install directory
const RNGLOG = '/tmp/rng.log';               // the recorder patches' PRNG log
const DEFAULT_CONFIG_PATH = '/home/rodney/.nethackrc';
const DEFAULT_DATETIME = '20000110090000';   // record-session.mjs's default

// Files a game leaves for the next game of the same session, as in the
// recorder's install directory: save files, bones and the score files.
// They live in the storage handle as latin1 strings under "vfs:/<path>",
// the key scheme of js/storage.js.  Lock and level files of an unfinished
// game are left out; the recorder removes them between games.
const STORAGE_PREFIX = 'vfs:/';
const PERSISTENT_FILE = /^(save\/.+|bon.+|record|xlogfile|logfile|livelog|perm|paniclog)$/;

// ── The options file ──

// The recorder runs `nethack -u <name>` with the name from OPTIONS=name:
// (an empty name makes the game ask "Who are you?").
export function playerName(rc) {
    for (const opt of optionItems(rc)) {
        if (opt.toLowerCase().startsWith('name:')) return opt.slice('name:'.length).trim();
    }
    return '';
}

function isOptionsLine(line) {
    return /^\s*OPTIONS\s*=/i.test(line);
}

function* optionItems(rc) {
    for (const line of String(rc || '').split('\n')) {
        if (!isOptionsLine(line)) continue;
        for (const item of line.slice(line.indexOf('=') + 1).split(',')) yield item.trim();
    }
}

// `mods` (phase2/extensions/API.md, "The mods option") chooses extension
// modules; it belongs to the host, and the C would report it as an unknown
// option.  Take it out of the options file the C reads, keeping the line
// count (option errors name the line), and return its last value.
export function takeModsOption(rc) {
    let mods = null;
    const lines = String(rc || '').split('\n').map((line) => {
        if (!isOptionsLine(line)) return line;
        const head = line.slice(0, line.indexOf('=') + 1);
        const kept = [];
        for (const item of line.slice(head.length).split(',')) {
            const m = /^\s*(!?)mods\s*(?::(.*))?$/i.exec(item);
            if (!m) kept.push(item);
            else mods = m[1] ? '' : (m[2] ?? '').trim();
        }
        if (kept.length === 0) return '#';
        return head + kept.join(',');
    });
    return { rc: lines.join('\n'), mods };
}

// A key is a byte in the tty's 8-bit input domain.  The recorder's pipe
// maps CR to LF, as a terminal's line discipline does (ICRNL).
export function keyByte(code) {
    const c = code & 0xff;
    return c === 13 ? 10 : c;
}

// ── PRNG log ──
// The recorder patches log "N rn2(12) = 2 @ caller(file.c:123)" for each
// gameplay PRNG call and "N ~drn2(4) = 1" for the display PRNG, plus Lua
// context lines.  An observation lists only the gameplay calls, as
// "rn2(12)=2".
const RNG_LINE = /^\d+ (rn2|rnd|rn1|rnl|rne|rnz|d)\((-?\d+(?:,-?\d+)?)\) = (-?\d+)/;

export function canonicalRngCalls(text) {
    const calls = [];
    for (const line of text.split('\n')) {
        const m = RNG_LINE.exec(line);
        if (m) calls.push(`${m[1]}(${m[2]})=${m[3]}`);
    }
    return calls;
}

// ── Files carried between games through the storage handle ──

function bytesToLatin1(bytes) {
    let s = '';
    for (let i = 0; i < bytes.length; i += 0x8000) {
        s += String.fromCharCode.apply(null, bytes.subarray(i, i + 0x8000));
    }
    return s;
}

function latin1ToBytes(s) {
    const out = new Uint8Array(s.length);
    for (let i = 0; i < s.length; i++) out[i] = s.charCodeAt(i) & 0xff;
    return out;
}

function storageKeys(storage) {
    const keys = [];
    for (let i = 0; i < (storage?.length ?? 0); i++) {
        const k = storage.key(i);
        if (k != null) keys.push(k);
    }
    return keys;
}

function listFiles(FS, dir, prefix = '') {
    const out = [];
    for (const name of FS.readdir(dir)) {
        if (name === '.' || name === '..') continue;
        const path = `${dir}/${name}`;
        if (FS.isDir(FS.stat(path).mode)) out.push(...listFiles(FS, path, `${prefix}${name}/`));
        else out.push(prefix + name);
    }
    return out;
}

function restoreFiles(FS, storage) {
    for (const k of storageKeys(storage)) {
        const rel = k.slice(STORAGE_PREFIX.length);
        if (!k.startsWith(STORAGE_PREFIX) || !PERSISTENT_FILE.test(rel)) continue;
        FS.writeFile(`${HACKDIR}/${rel}`, latin1ToBytes(storage.getItem(k) || ''));
    }
}

// Copy the game's persistent files into storage, and drop the ones the
// game deleted (a restored save file, used-up bones).
function persistFiles(FS, storage) {
    if (!storage) return;
    const present = new Set();
    for (const rel of listFiles(FS, HACKDIR)) {
        if (!PERSISTENT_FILE.test(rel)) continue;
        present.add(STORAGE_PREFIX + rel);
        storage.setItem(STORAGE_PREFIX + rel, bytesToLatin1(FS.readFile(`${HACKDIR}/${rel}`)));
    }
    for (const k of storageKeys(storage)) {
        if (k.startsWith(STORAGE_PREFIX) && !present.has(k)
            && PERSISTENT_FILE.test(k.slice(STORAGE_PREFIX.length))) {
            storage.removeItem(k);
        }
    }
}

function debugOutput() {
    const debug = globalThis.process?.env?.NH_DEBUG;
    const out = (s) => { if (debug) console.log('[nethack]', s); };
    return { print: out, printErr: out };
}

// ── The engine ──

export class NethackEngine {
    // config: the Phase II launch config { seed, datetime, tzOffset,
    // nethackrc, unix_username?, configfile_path? }; storage: the
    // localStorage-shaped handle shared by the games of one session.
    // `livesnap`: a Livesnap session record to resume instead of starting
    // a new game (js/livesnap.js has checked it against `config`).
    constructor(config = {}, { storage = null, livesnap = null } = {}) {
        this.config = config;
        this.storage = storage;
        this.livesnap = livesnap;
        const { rc, mods } = takeModsOption(config.nethackrc);
        this.nethackrc = rc;
        // the configured extension modules (phase2/extensions/API.md)
        this.extensions = new ExtensionHost(config.jsModules, mods);
        this.M = null;
        this.exited = false;
        this.turn = 0;
        this.screen = null;       // the settled screen at the last key read
        this.atCommand = false;   // that key read starts a new command
        this.frames = [];         // animation frames since the last observation
        this.rngOffset = 0;       // bytes of the PRNG log already reported
        this.giveKey = null;      // resolves the game's pending key read
        this.pause = null;        // settles when the game pauses or exits
        // Sees each finished extended-command line first (the undo
        // history takes #undo and #redo); returns true to take it.
        this.onExtendedCommand = null;
    }

    // Where the game finds .nethackrc.  The recorder plays a session that
    // names its options file (configfile_path) with HOME in that directory;
    // the path shows on screen in option help and option errors.
    homeDir() {
        const path = this.config.configfile_path;
        const file = typeof path === 'string' && path.startsWith('/') && path.endsWith('/.nethackrc')
            ? path : DEFAULT_CONFIG_PATH;
        return file.slice(0, -'/.nethackrc'.length) || '/';
    }

    // The recorder's environment (scripts/record-session.mjs).  The C runtime
    // copies the environment at start-up, so this goes in from preRun.
    environment() {
        const c = this.config;
        const env = {
            HOME: this.homeDir(),
            NETHACKDIR: HACKDIR,
            HACKDIR,
            TERM: 'xterm-256color',
            NETHACK_NO_DELAY: '1',
            NETHACK_SEED: String(c.seed ?? 0),
            NETHACK_FIXED_DATETIME: c.datetime || DEFAULT_DATETIME,
            NETHACK_TZOFFSET: String(c.tzOffset ?? 0),   // read by c/jsglue.c
            NETHACK_RNGLOG: RNGLOG,
            NOMUX_MARKERS: '1',
            NETHACK_RAW_KEYS: '1',
        };
        if (typeof c.unix_username === 'string') {
            env.USER = c.unix_username;
            env.LOGNAME = c.unix_username;
        }
        return env;
    }

    nextPause() {
        let settle;
        const promise = new Promise((resolve) => { settle = resolve; });
        this.pause = { promise, settle };
        return promise;
    }

    paused() {
        this.pause?.settle();
    }

    onFrame(isInput, col, row, payload, atCommand, turn) {
        const screen = decodeFrame(payload, col, row);
        this.turn = Math.max(0, turn);
        if (!isInput) {
            this.frames.push(screen);
            return;
        }
        this.screen = screen;
        this.atCommand = !!atCommand;
    }

    onExit() {
        if (this.exited) return;
        this.exited = true;
        this.extensions.ended = true;
        if (this.M) persistFiles(this.M.FS, this.storage);
        this.paused();
    }

    // Leave the PRNG calls logged so far unreported (after an undo or redo,
    // which plays nothing).
    skipRng() {
        try { this.rngOffset = this.M.FS.stat(RNGLOG).size; } catch { /* no log yet */ }
    }

    // The PRNG calls logged since the last observation (whole lines only).
    readRng() {
        const FS = this.M?.FS;
        let size;
        try { size = FS.stat(RNGLOG).size; } catch { return []; }
        if (size <= this.rngOffset) return [];
        const bytes = new Uint8Array(size - this.rngOffset);
        const stream = FS.open(RNGLOG, 'r');
        try { FS.read(stream, bytes, 0, bytes.length, this.rngOffset); } finally { FS.close(stream); }
        const end = bytes.lastIndexOf(10) + 1;
        this.rngOffset += end;
        return canonicalRngCalls(new TextDecoder().decode(bytes.subarray(0, end)));
    }

    observe() {
        const observation = {
            phase: this.exited ? 'terminal' : this.atCommand ? 'command' : 'prompt',
            turn: this.turn,
            screen: this.screen ?? decodeFrame('', 0, 0),
            rng: this.readRng(),
            animationFrames: this.frames,
        };
        this.frames = [];
        return observation;
    }

    // Start the game and run it to its first key read.
    async start() {
        const firstPause = this.nextPause();
        this.M = await createNetHack({
            noInitialRun: true,
            thisProgram: `${HACKDIR}/nethack`,
            preRun: [(M) => { Object.assign(M.ENV, this.environment()); }],
            ...debugOutput(),
            nhNextKey: () => new Promise((resolve) => {
                this.giveKey = resolve;
                this.paused();
            }),
            nhFrame: (isInput, _seq, col, row, payload, atCommand, turn) =>
                this.onFrame(isInput, col, row, payload, atCommand, turn),
            nhExtCmd: (line) => (this.onExtendedCommand?.(line) ? 1 : 0),
            nhExt: this.extensions,
            onExit: () => this.onExit(),
            onAbort: () => this.onExit(),
        });
        this.extensions.attach(this.M);
        this.extensions.onExit = () => this.onExit();
        const { FS } = this.M;
        FS.mkdirTree(this.homeDir());
        FS.mkdirTree('/tmp');
        FS.mkdirTree(`${HACKDIR}/save`);
        FS.writeFile(`${this.homeDir()}/.nethackrc`, this.nethackrc);
        restoreFiles(FS, this.storage);
        // c/livesnap-import.c reads the record in place of a save file
        if (this.livesnap) FS.writeFile(`${HACKDIR}/livesnap-import.json`, JSON.stringify(this.livesnap));
        try {
            this.M.callMain(['-d', HACKDIR, '-u', playerName(this.nethackrc)]);
        } catch (e) {
            if (e?.name !== 'ExitStatus') throw e;
            this.onExit();
        }
        await firstPause;
        return this.observe();
    }

    // Hand the game one key and run it to its next key read (or its end).
    async step(key) {
        if (this.exited || !this.giveKey) return this.observe();
        const give = this.giveKey;
        this.giveKey = null;
        const nextPause = this.nextPause();
        give(keyByte(String(key).charCodeAt(0)));
        await nextPause;
        return this.observe();
    }

    // Stop here, as the recorder stops a game it has no more keys for, and
    // keep the files the next game of the session may read.
    close() {
        if (this.M && !this.exited) persistFiles(this.M.FS, this.storage);
        this.M = null;
        this.giveKey = null;
        this.pause = null;
    }
}
