// play.js — interactive play in the browser page (index.html).
//
// The page calls NethackGame.start() once and feedKey() for each key the
// player types (through moveloop_core() in js/allmain.js).  The game is
// the same engine the Phase II adapter drives (js/engine.js); each settled
// screen is drawn into the page's Terminal.

import { game } from './gstate.js';
import { NethackEngine } from './engine.js';

// The page's Terminal takes NetHack's CLR_* color numbers.  An observation
// gives 'default' for the terminal's own color (NetHack's gray), and 8 for
// the dark gray that stands in for black.
function terminalColor(color) {
    if (color === 'default') return 7;
    return color === 8 ? 0 : color;
}

function drawScreen(display, screen) {
    screen.cells.forEach((row, r) => {
        row.forEach((cell, c) => display.setCell(c, r, cell.ch, terminalColor(cell.color), cell.attr));
    });
    display.setCursor(screen.cursor.col, screen.cursor.row);
}

// The page passes no datetime; play at the player's own date and time.
function localDatetime(d) {
    const p = (n, w = 2) => String(n).padStart(w, '0');
    return `${p(d.getFullYear(), 4)}${p(d.getMonth() + 1)}${p(d.getDate())}`
        + `${p(d.getHours())}${p(d.getMinutes())}${p(d.getSeconds())}`;
}

export class NethackGame {
    constructor(opts = {}) {
        this._seed = opts.seed ?? 0;
        this._datetime = opts.datetime || null;
        this._nethackrc = opts.nethackrc || '';
        this._storage = opts.storage || null;   // the page may set this after construction
        this._pendingDisplay = null;
        this.exited = false;
        this._engine = null;
    }

    _show(observation) {
        if (game.nhDisplay) drawScreen(game.nhDisplay, observation.screen);
        if (observation.phase === 'terminal') {
            this.exited = true;
            game.program_state.gameover = true;
        }
    }

    // Start the game and run it until it first waits for a key.
    async start() {
        game.nhDisplay = this._pendingDisplay || game.nhDisplay || null;
        this._pendingDisplay = null;
        game.nhGame = this;
        game.program_state = { gameover: false };
        const now = new Date();
        this._engine = new NethackEngine({
            seed: this._seed,
            datetime: this._datetime || localDatetime(now),
            tzOffset: now.getTimezoneOffset(),   // minutes west of UTC, as tzOffset
            nethackrc: this._nethackrc,
        }, { storage: this._storage });
        this._show(await this._engine.start());
    }

    // Give the game one key and wait until it wants the next one.
    async feedKey(code) {
        if (this.exited || !this._engine) return;
        this._show(await this._engine.step(String.fromCharCode(code & 0xff)));
    }
}
