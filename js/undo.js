// undo.js — undo and redo (phase2/UNDO.md) for the compiled NetHack.
//
// How it works
//
// Everything a game is lives in two places: the compiled engine's memory
// (one byte array holding the map, monsters, objects, the hero and the PRNG
// state) and the few files the game writes (level files, save files).  A
// history point is therefore "memory and files as they were at a command
// boundary".  We keep:
//
//   - a copy of memory at the current point (the "shadow"), and
//   - for each move, the 4 KB pages and the files the move changed, each
//     with its contents before and after the move.
//
// When a move ends we compare memory with the shadow to find the pages it
// changed.  Undo writes the "before" pages back, newest move first; redo
// writes the "after" pages forward.  Nothing is replayed, so the restored
// game is exactly the one that was played, PRNG state included, and an
// undo or redo plays no game code (its observation has no PRNG calls).
//
// While the game waits for a key, its C call stack is parked in a buffer in
// that same memory (Asyncify).  Each point remembers where that buffer and
// the stack pointer were, so the game resumes from the restored point.
//
// The rules for which keys undo, what counts as a move, the redo tail and
// the undo conduct are in UndoSession below.

import { HACKDIR, keyByte } from './engine.js';

const PAGE = 4096;
const KEY_UNDO = 0x1a;        // ^Z
const KEY_UNDO_SWAPPED = 0x19; // ^Y, when number_pad:-1 swaps y and z
const KEY_EXTENDED = 0x23;    // #

const isDigit = (code) => code >= 0x30 && code <= 0x39;

// ── Memory: the pages a move changed ──

// Memory is compared a block of pages at a time; only a block that differs
// is compared page by page.  A move changes a few pages of a few blocks.
const BLOCK = 16 * PAGE;

// Whether bytes `from` to `to` (whole words) are the same in both byte
// arrays.  Node compares them natively; a browser compares them word by word.
function sameRange(a, b, from, to) {
    if (globalThis.Buffer) return Buffer.compare(a.subarray(from, to), b.subarray(from, to)) === 0;
    const x = new Int32Array(a.buffer, from, (to - from) / 4), y = new Int32Array(b.buffer, from, (to - from) / 4);
    for (let i = 0; i < x.length; i++) if (x[i] !== y[i]) return false;
    return true;
}

class MemoryHistory {
    constructor(M) {
        this.M = M;
        // Below this the memory is read-only data, never written.
        this.start = Math.floor((M._js_rodata_end() >>> 0) / PAGE) * PAGE;
        this.size = this.inUse();
        this.shadow = M.HEAPU8.slice(0, this.size);   // memory at the current point
    }

    // Memory above the top of the C heap is never used.
    inUse() {
        const top = this.M._js_heap_end() >>> 0;
        return Math.min(this.M.HEAPU8.length, Math.ceil(top / PAGE) * PAGE);
    }

    growShadow(size) {
        if (size <= this.shadow.length) return;
        const bigger = new Uint8Array(size);   // memory the heap grew into was zero
        bigger.set(this.shadow);
        this.shadow = bigger;
    }

    // The pages that differ from the shadow, as { at, before, after }; the
    // shadow is brought up to date.
    takeChanges() {
        const memory = this.M.HEAPU8;
        this.size = Math.max(this.size, this.inUse());
        this.growShadow(this.size);
        const changes = [];
        for (let block = this.start; block < this.size; block += BLOCK) {
            const blockEnd = Math.min(block + BLOCK, this.size);
            if (sameRange(memory, this.shadow, block, blockEnd)) continue;
            for (let at = block; at < blockEnd; at += PAGE) {
                if (sameRange(memory, this.shadow, at, at + PAGE)) continue;
                const after = memory.slice(at, at + PAGE);
                changes.push({ at, before: this.shadow.slice(at, at + PAGE), after });
                this.shadow.set(after, at);
            }
        }
        return changes;
    }

    // Write pages into memory (and the shadow).
    write(at, bytes) {
        this.M.HEAPU8.set(bytes, at);
        this.shadow.set(bytes, at);
    }

    // Put memory back to the shadow (undo whatever ran since the point).
    revert() {
        for (const change of this.takeChanges()) this.write(change.at, change.before);
    }
}

// ── Files: level files, saves and the like that a move wrote ──

class FileHistory {
    constructor(FS, roots) {
        this.FS = FS;
        this.roots = roots;
        this.files = new Map();   // path → { stamp, bytes } at the current point
        for (const [path, node] of this.list()) this.files.set(path, this.read(path, node));
        this.watchWrites();
    }

    // The files are looked at again only after a move wrote to one.  Every
    // change goes through these file system calls; writes to the terminal
    // (/dev/tty) and to the PRNG log in /tmp, made on most moves, are not
    // the game's files.
    watchWrites() {
        this.written = false;
        const notGameFile = (path) => typeof path === 'string' && (path.startsWith('/dev/') || path.startsWith('/tmp/'));
        for (const name of ['open', 'write', 'unlink', 'rename', 'truncate', 'mknod', 'mkdir', 'rmdir']) {
            const call = this.FS[name];
            this.FS[name] = (target, ...rest) => {   // target: a path, or an open file for write
                if (!notGameFile(typeof target === 'string' ? target : target?.path)) this.written = true;
                return call.call(this.FS, target, ...rest);
            };
        }
    }

    // Every file under the roots, as [path, node], read straight from the
    // in-memory file system's directory nodes (no path lookups per file).
    list() {
        const out = [];
        const walk = (dir, node) => {
            for (const [name, child] of Object.entries(node.contents)) {
                const path = `${dir}/${name}`;
                if (this.FS.isDir(child.mode)) walk(path, child);
                else out.push([path, child]);
            }
        };
        for (const root of this.roots) {
            try { walk(root, this.FS.lookupPath(root).node); } catch { /* not there */ }
        }
        return out;
    }

    // Changes when the file is written (time and size).
    stamp(node) {
        return `${+node.mtime}:${node.usedBytes}`;
    }

    read(path, node) {
        return { stamp: this.stamp(node), bytes: this.FS.readFile(path) };
    }

    // Files created, changed or removed since the current point, as
    // { path, before, after } (null when the file did not exist).
    takeChanges() {
        const changes = [];
        if (!this.written) return changes;
        this.written = false;
        const seen = new Set();
        for (const [path, node] of this.list()) {
            seen.add(path);
            const old = this.files.get(path);
            if (old && old.stamp === this.stamp(node)) continue;
            const now = this.read(path, node);
            if (old && sameBytes(old.bytes, now.bytes)) { old.stamp = now.stamp; continue; }
            changes.push({ path, before: old ? old.bytes : null, after: now.bytes });
            this.files.set(path, now);
        }
        for (const [path, old] of this.files) {
            if (seen.has(path)) continue;
            changes.push({ path, before: old.bytes, after: null });
            this.files.delete(path);
        }
        return changes;
    }

    write(path, bytes) {
        if (bytes === null) {
            try { this.FS.unlink(path); } catch { /* already gone */ }
            this.files.delete(path);
        } else {
            this.FS.writeFile(path, bytes);
            this.files.set(path, { stamp: this.stamp(this.FS.lookupPath(path).node), bytes });
        }
    }

    revert() {
        for (const change of this.takeChanges()) this.write(change.path, change.before);
    }
}

function sameBytes(a, b) {
    if (a.length !== b.length) return false;
    for (let i = 0; i < a.length; i++) if (a[i] !== b[i]) return false;
    return true;
}

// ── The history: points and the moves between them ──

class UndoHistory {
    constructor(engine, limit) {
        this.engine = engine;
        this.limit = limit;
        this.memory = new MemoryHistory(engine.M);
        this.files = new FileHistory(engine.M.FS, [HACKDIR, engine.homeDir()]);
        this.points = [this.here()];   // points[i]: what the player saw at boundary i
        this.moves = [];               // moves[i]: what changed from point i to point i+1
        this.pos = 0;                  // the point the game is at
        this.dirty = false;            // keys went to the game since the point was reached
    }

    // What is needed to show and resume the game at this boundary.
    here() {
        const { M } = this.engine;
        return {
            screen: this.engine.screen,
            turn: this.engine.turn,
            parkedStack: M.Asyncify.currData,   // where the waiting C stack is kept
            stackPointer: M.stackSave(),
        };
    }

    canRedo() {
        return this.pos < this.points.length - 1;
    }

    // A move just ended at a new boundary: forget the redo tail, keep what
    // the move changed, and keep only `limit` moves behind the new point.
    recordMove() {
        this.points.length = this.pos + 1;
        this.moves.length = this.pos;
        this.moves.push({ memory: this.memory.takeChanges(), files: this.files.takeChanges() });
        this.points.push(this.here());
        this.pos++;
        this.dirty = false;
        while (this.pos > this.limit) {
            this.points.shift();
            this.moves.shift();
            this.pos--;
        }
    }

    // The game is at a boundary that is not a new move (a cancelled
    // extended-command prompt): the keys join the previous move, which now
    // ends here; with no previous move this becomes the starting point.
    joinPreviousMove() {
        const memory = this.memory.takeChanges();
        const files = this.files.takeChanges();
        if (this.pos > 0) {
            const move = this.moves[this.pos - 1];
            mergeChanges(move.memory, memory, (c) => c.at);
            mergeChanges(move.files, files, (c) => c.path);
        }
        this.points[this.pos] = this.here();
        this.dirty = false;
    }

    // Go to point `target`: first undo whatever ran since the current point,
    // then write each page and file once, with its contents at the target.
    goTo(target) {
        if (this.dirty) {
            this.memory.revert();
            this.files.revert();
        }
        const back = target < this.pos;
        const steps = back
            ? this.moves.slice(target, this.pos)          // oldest first: its "before" wins
            : this.moves.slice(this.pos, target).reverse(); // newest first: its "after" wins
        const side = back ? 'before' : 'after';
        const pagesDone = new Set();
        const filesDone = new Set();
        for (const move of steps) {
            for (const change of move.memory) {
                if (pagesDone.has(change.at)) continue;
                pagesDone.add(change.at);
                this.memory.write(change.at, change[side]);
            }
            for (const change of move.files) {
                if (filesDone.has(change.path)) continue;
                filesDone.add(change.path);
                this.files.write(change.path, change[side]);
            }
        }
        this.pos = target;
        this.dirty = false;
        this.resumeAt(this.points[target]);
    }

    // Make the engine wait for a key exactly as it did at this point.
    resumeAt(point) {
        const { engine } = this;
        engine.M.Asyncify.currData = point.parkedStack;
        engine.M.stackRestore(point.stackPointer);
        engine.screen = point.screen;
        engine.turn = point.turn;
        engine.atCommand = true;
        engine.frames = [];
        engine.skipRng();
    }
}

// Fold later changes into a move: a page or file it already changed keeps
// its "before" and takes the new "after".
function mergeChanges(into, later, keyOf) {
    const index = new Map(into.map((c) => [keyOf(c), c]));
    for (const change of later) {
        const earlier = index.get(keyOf(change));
        if (earlier) earlier.after = change.after;
        else into.push(change);
    }
}

// A count typed at a command boundary, which may end in the undo key
// (87^Z, or n87^Z with the number pad on).
class TypedCount {
    constructor(withN) {
        this.withN = withN;   // the number pad's count prefix 'n' was typed
        this.digits = '';
    }

    get moves() {
        if (this.digits === '') return this.withN ? 1 : 0;   // a bare n^Z undoes one move
        return parseInt(this.digits, 10);                      // 0^Z is not an undo
    }
}

// ── The player's side: which keys undo, and what is a move ──

export class UndoSession {
    constructor(engine, { historyLimit } = {}) {
        this.engine = engine;
        this.limit = Math.min(250, Math.max(1, historyLimit ?? 100));
        this.history = null;          // starts at the first command prompt
        this.moveStarted = false;     // keys of a move have been typed since the boundary
        this.count = null;            // a count typed at the boundary (TypedCount)
        this.typingExtended = false;  // the move began with '#'
        this.request = null;          // what the '#' line asked for, seen by onExtendedLine
        engine.onExtendedCommand = (line) => this.onExtendedLine(line);
    }

    // History begins at the first command prompt.
    begin(observation) {
        if (!this.history && observation.phase === 'command') {
            this.history = new UndoHistory(this.engine, this.limit);
        }
        return observation;
    }

    // Options are the game's own, read when needed (they can change in play).
    undoEnabled() { return !!this.engine.M._js_undo_enabled(); }
    numberPad() { return !!this.engine.M._js_number_pad(); }
    undoKey() { return this.engine.M._js_swap_yz() ? KEY_UNDO_SWAPPED : KEY_UNDO; }

    // A move that resumes play while undone moves wait to be redone will
    // discard them; it raises the undo conduct before it is played.
    startMove() {
        if (this.history.canRedo()) this.engine.M._js_count_undo_conduct();
    }

    async step(key) {
        const engine = this.engine;
        if (!this.history || engine.exited) return this.begin(await engine.step(key));
        const code = keyByte(String(key).charCodeAt(0));
        const atBoundary = engine.atCommand && !this.moveStarted;
        const undoOn = this.undoEnabled();

        if (undoOn && code === this.undoKey()) {
            if (atBoundary) return this.jump(-1);
            if (this.count && this.count.moves > 0) return this.jump(-this.count.moves);
            // otherwise the key is an ordinary key for whatever reads it
        }

        if (atBoundary) {
            this.moveStarted = true;
            if (undoOn && (this.numberPad() ? code === 0x6e /* n */ : isDigit(code))) {
                this.count = new TypedCount(this.numberPad());
                if (isDigit(code)) this.count.digits += String.fromCharCode(code);
            } else if (code === KEY_EXTENDED) {
                this.typingExtended = true;   // it may turn out to be #undo, #redo or a cancel,
                this.startMove();             // which jump() takes back with the move's memory
            } else {
                this.startMove();
            }
        } else if (this.count) {
            if (isDigit(code)) {
                this.count.digits += String.fromCharCode(code);
            } else if (code === KEY_EXTENDED) {
                this.count = null;            // a count before '#' is ignored (3#undo is #undo)
                this.typingExtended = true;
                this.startMove();
            } else {
                this.count = null;            // the count belongs to a command after all
                this.startMove();
            }
        }
        this.history.dirty = true;
        return this.afterKey(await engine.step(key));
    }

    afterKey(observation) {
        if (observation.phase !== 'command') return observation;   // the move goes on
        const request = this.request;
        this.request = null;
        this.moveStarted = false;
        this.count = null;
        this.typingExtended = false;
        switch (request?.kind) {
            case 'undo': return this.jump(-request.moves);
            case 'redo': return this.jump(request.moves);
            case 'nothing': return this.jump(0);
            case 'cancel':
                // With moves waiting to be redone, the screen goes back to how
                // it was before '#'.  Otherwise the screen after the cancel
                // stays and the keys join the previous move.
                if (this.history.canRedo()) return this.jump(0);
                this.history.joinPreviousMove();
                return observation;
            default:
                this.history.recordMove();
                return observation;
        }
    }

    // The engine hands over each finished '#' line ("" when cancelled)
    // before the game acts on it.  Returns true to take it.
    onExtendedLine(line) {
        if (!this.history || !this.typingExtended) return false;
        if (line === '') {
            this.request = { kind: 'cancel' };
            return false;
        }
        // Command names match regardless of case, as NetHack's own do.
        const m = /^(undo|redo)(?: (\d+))?$/i.exec(line);
        const kind = m?.[1].toLowerCase();
        if (m && m[2] === undefined) {
            // A bare #undo or #redo; with undo off it does nothing and is not a move.
            this.request = this.undoEnabled() ? { kind, moves: 1 } : { kind: 'nothing' };
            return true;
        }
        if (m && this.undoEnabled() && parseInt(m[2], 10) >= 1) {
            this.request = { kind, moves: parseInt(m[2], 10) };
            return true;
        }
        // Any other line is a move (#undo 0 is an unknown extended command).
        return false;
    }

    // Undo (moves < 0) or redo (moves > 0) as far as the history allows;
    // 0 returns to the current point.  Shows the boundary reached, exactly
    // as it was shown, and plays nothing.
    jump(moves) {
        const history = this.history;
        const target = Math.min(history.points.length - 1, Math.max(0, history.pos + moves));
        history.goTo(target);
        this.moveStarted = false;
        this.count = null;
        this.typingExtended = false;
        this.request = null;
        const point = history.points[target];
        return { phase: 'command', turn: point.turn, screen: point.screen, rng: [], animationFrames: [] };
    }
}
