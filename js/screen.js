// screen.js — one captured frame as a Phase II screen object.
//
// The compiled game keeps the recorder's shadow copy of the terminal (the
// nomux buffer in nethack-c/patches/006-nomux-capture.patch) and writes it
// out at every key read and animation frame: 24 rows separated by '\n',
// with SGR codes for color and attributes and SO/SI around characters drawn
// from the DEC line-drawing set.  decodeFrame() turns that text into the
// { cells, cursor } object the Phase II judge compares (phase2/README.md,
// "Launch config and observation").

import { DEC_TO_UNICODE } from './terminal.js';

const ROWS = 24;
const COLS = 80;

// The capture only writes these SGR parameters (nomux_capture_screen).
// Colors: 39 is the terminal's default color, 30–37 the eight ANSI
// colors (palette 0–7), 90–97 the bright ones (palette 8–15).
// Attributes are the judge's bits: 1 inverse, 2 bold, 4 underline.
function applySgr(param, state) {
    if (param === 0) { state.color = 'default'; state.attr = 0; }
    else if (param === 7) state.attr |= 1;
    else if (param === 27) state.attr &= ~1;
    else if (param === 1) state.attr |= 2;
    else if (param === 22) state.attr &= ~2;
    else if (param === 4) state.attr |= 4;
    else if (param === 24) state.attr &= ~4;
    else if (param === 39) state.color = 'default';
    else if (param >= 30 && param <= 37) state.color = param - 30;
    else if (param >= 90 && param <= 97) state.color = param - 90 + 8;
}

function blankCell() {
    return { ch: ' ', color: 'default', attr: 0 };
}

function decodeRow(line) {
    const row = [];
    const state = { color: 'default', attr: 0 };
    let decGraphics = false;
    for (let i = 0; i < line.length && row.length < COLS;) {
        const ch = line[i];
        if (ch === '\x1b' && line[i + 1] === '[') {
            const end = line.indexOf('m', i + 2);
            for (const p of line.slice(i + 2, end).split(';')) applySgr(Number(p || 0), state);
            i = end + 1;
        } else if (ch === '\x0e') {
            decGraphics = true;
            i++;
        } else if (ch === '\x0f') {
            decGraphics = false;
            i++;
        } else {
            const shown = decGraphics ? (DEC_TO_UNICODE[ch] || ch) : ch;
            row.push({ ch: shown, color: state.color, attr: state.attr });
            i++;
        }
    }
    while (row.length < COLS) row.push(blankCell());
    return row;
}

// Most rows are the same from one frame to the next (the map, the status
// lines), so decoded rows are shared: a row's cells depend only on its text.
// Observations never change their rows, so sharing them is safe; the cache
// is a pure memo, cleared when it grows large.
const decodedRows = new Map();
const MAX_DECODED_ROWS = 4096;

function rowFor(line) {
    let row = decodedRows.get(line);
    if (!row) {
        if (decodedRows.size >= MAX_DECODED_ROWS) decodedRows.clear();
        row = decodeRow(line);
        decodedRows.set(line, row);
    }
    return row;
}

// payload: the captured text; col, row: where the cursor was.
export function decodeFrame(payload, col, row) {
    const lines = payload.split('\n');
    const cells = [];
    for (let r = 0; r < ROWS; r++) cells.push(rowFor(lines[r] || ''));
    return { cells, cursor: { row, col, visible: true } };
}
