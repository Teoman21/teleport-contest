#!/usr/bin/env node
// phase2-undo-test.mjs — check undo and redo (phase2/UNDO.md) against the
// game itself.
//
// The kit has no undo recordings, but undo has an exact meaning: after
// playing A B C D E F, `#undo 5` and then B C G, the game is the one you get
// by playing A B C G.  Each case below plays a branch with undo or redo and
// compares its observations (screen, turn, PRNG calls) with a fresh game
// played without them.
//
// Usage: node scripts/phase2-undo-test.mjs

import { isDeepStrictEqual } from 'node:util';
import { createSession } from '../phase2-adapter.mjs';

const RC = [
    'OPTIONS=name:Undoer,role:Valkyrie,race:human,gender:female,align:neutral',
    'OPTIONS=!autopickup,!legacy,!tutorial,suppress_alert:3.4.3,pettype:none,time',
].join('\n') + '\n';
const WIZARD_RC = RC + 'OPTIONS=playmode:debug\n';
const config = (rc = RC, extra = {}) => ({ seed: 4242, datetime: '20261201120000', tzOffset: 300, nethackrc: rc, ...extra });

const ESC = '\x1b', UNDO = '\x1a';
const line = (s) => [...s, '\n'];

// Play keys; return every observation (the first is the launch).
async function play(cfg, keys) {
    const { session, observation } = await createSession(cfg, {});
    const out = [observation];
    for (const k of keys) out.push(await session.step(k));
    await session.close();
    return out;
}

const text = (screen) => screen.cells.map((r) => r.map((c) => c.ch).join('').trimEnd()).join('\n');
const sameScreen = (a, b) => isDeepStrictEqual(a.screen, b.screen) && a.turn === b.turn;

let failures = 0;
function check(name, ok, detail = '') {
    console.log(`${ok ? 'ok  ' : 'FAIL'} ${name}${ok || !detail ? '' : `\n     ${detail}`}`);
    if (!ok) failures++;
}

// The last observations of two plays agree (screens, turns and PRNG calls).
function sameTail(a, b, n) {
    const ta = a.slice(-n), tb = b.slice(-n);
    return ta.every((o, i) => sameScreen(o, tb[i]) && isDeepStrictEqual(o.rng, tb[i].rng));
}

const A = 's', B = 'j', C = 'l', D = 'k', E = 'h', F = 's', G = 'j';

// 1. The spec's example.
{
    const undone = await play(config(), [A, B, C, D, E, F, '#', ...line('undo 5'), B, C, G]);
    const fresh = await play(config(), [A, B, C, G]);
    const afterUndo = undone[1 + 6 + 8 - 1];
    check('#undo 5 shows the screen after A', sameScreen(afterUndo, fresh[1]));
    check('#undo 5 plays nothing (rng [], no frames)', afterUndo.rng.length === 0 && afterUndo.animationFrames.length === 0);
    check('A B C D E F #undo 5 B C G == A B C G', sameTail(undone, fresh, 3));
}

// 2. ^Z twice, #redo 2, then a new move.
{
    const branch = await play(config(), [A, B, C, UNDO, UNDO, '#', ...line('redo 2'), D]);
    const fresh = await play(config(), [A, B, C, D]);
    check('^Z ^Z returns to after A', sameScreen(branch[5], fresh[1]));
    check('#redo 2 returns to after C', sameScreen(branch.at(-2), fresh[3]));
    check('play after redo == A B C D', sameTail(branch, fresh, 1));
}

// 3. A counted ^Z; and a count typed first is discarded.
{
    const branch = await play(config(), [A, B, C, D, '3', UNDO, E]);
    const fresh = await play(config(), [A, E]);
    check('3^Z undoes three moves', sameScreen(branch[6], fresh[1]));
    check('play after 3^Z == A E', sameTail(branch, fresh, 1));
}

// 4. Undo across a level change (wizard-mode level teleport): files too.
{
    const teleport = ['\x16', ...line('4')];
    const branch = await play(config(WIZARD_RC), [A, ...teleport, B, '#', ...line('undo 2'), C, D]);
    const fresh = await play(config(WIZARD_RC), [A, C, D]);
    check('undo back across a level teleport == A C D', sameTail(branch, fresh, 2));
    const again = await play(config(WIZARD_RC), [A, ...teleport, B, '#', ...line('undo 2'), ...teleport, B]);
    const once = await play(config(WIZARD_RC), [A, ...teleport, B]);
    check('the same level teleport after the undo builds the same level', sameTail(again, once, 1),
        text(again.at(-1).screen).split('\n').slice(0, 3).join(' | '));
}

// 5. The undo conduct.
{
    const conduct = await play(config(), [A, B, UNDO, C, '#', ...line('conduct')]);
    const shown = text(conduct.at(-1).screen);
    check('#conduct after resuming play shows "You have used undo once."', /You have used undo once\./.test(shown),
        shown.split('\n').filter(Boolean).slice(-4).join(' | '));
    const plain = await play(config(), [A, B, '#', ...line('conduct')]);
    check('#conduct without undo has no undo line', !/used undo/.test(text(plain.at(-1).screen)));
    const redone = await play(config(), [A, B, UNDO, '#', ...line('redo'), '#', ...line('conduct')]);
    check('redo alone does not count as using undo', !/used undo/.test(text(redone.at(-1).screen)));
}

// 6. A cancelled # prompt.
{
    const waiting = await play(config(), [A, B, UNDO, '#', ESC, '#', ...line('redo')]);
    const fresh = await play(config(), [A, B]);
    check('cancel with moves waiting shows the screen from before #', sameScreen(waiting[5], waiting[3]));
    check('...and keeps them for #redo', sameScreen(waiting.at(-1), fresh[2]));
    const none = await play(config(), [A, '#', ESC, UNDO]);
    const start = await play(config(), []);
    check('cancel with nothing waiting is not a move (^Z after it undoes A)', sameScreen(none.at(-1), start[0]));
}

// 7. The history limit.
{
    const limited = await play(config(RC, { historyLimit: 3 }), [A, B, C, D, E, '#', ...line('undo 10')]);
    const fresh = await play(config(), [A, B]);
    check('historyLimit 3 keeps three moves', sameScreen(limited.at(-1), fresh[2]));
}

// 8. The undo option off: ^Z is NetHack's suspend command.
{
    const off = await play(config(RC + 'OPTIONS=!undo\n'), [A, UNDO]);
    check('with !undo, ^Z says "Suspend command not available."', /Suspend command not available/.test(text(off.at(-1).screen)));
    const bare = await play(config(RC + 'OPTIONS=!undo\n'), [A, '#', ...line('undo')]);
    check('with !undo, a bare #undo changes nothing', sameScreen(bare.at(-1), bare[1]));
}

// 9. Nothing to undo; redo with nothing waiting.
{
    const start = await play(config(), [UNDO, '#', ...line('redo')]);
    check('^Z at the first prompt changes nothing', sameScreen(start[1], start[0]) && sameScreen(start.at(-1), start[0]));
}

// 10. Counts and keys around the edges.
{
    const zero = await play(config(), [A, '0', UNDO]);
    check('0^Z is not an undo (the game gets ^Z)', /Suspend command not available/.test(text(zero.at(-1).screen)));
    const unknown = await play(config(), [A, '#', ...line('undo 0')]);
    check('#undo 0 is an unknown extended command', /#undo 0: unknown extended command\./.test(text(unknown.at(-1).screen)));
    const untrap = await play(config(), [A, '#', ...line('u')]);
    // #untrap asks for a direction
    check('#u still completes to #untrap', /In what direction\?/.test(text(untrap.at(-1).screen)),
        text(untrap.at(-1).screen).split('\n')[0]);
    const prefixed = await play(config(), [A, B, '3', '#', ...line('undo')]);
    const fresh = await play(config(), [A]);
    check('3#undo undoes one move (the count is ignored)', sameScreen(prefixed.at(-1), fresh[1]));
    const upper = await play(config(), [A, B, '#', ...line('UNDO')]);
    check('#UNDO undoes like #undo', sameScreen(upper.at(-1), fresh[1]));
}

// 11. The number pad: the count comes after 'n'; ^Y undoes when y and z swap.
{
    const NUMPAD = RC + 'OPTIONS=number_pad:1\n';
    const n1 = await play(config(NUMPAD), ['4', '6', 'n', UNDO]);
    const fresh = await play(config(NUMPAD), ['4']);
    check('number pad: n^Z undoes one move', sameScreen(n1.at(-1), fresh[1]));
    const n2 = await play(config(NUMPAD), ['4', '6', '2', 'n', '2', UNDO]);
    check('number pad: n2^Z undoes two moves', sameScreen(n2.at(-1), fresh[1]));
    const SWAPPED = RC + 'OPTIONS=number_pad:-1\n';
    const swapped = await play(config(SWAPPED), [A, B, '\x19']);
    const plainA = await play(config(SWAPPED), [A]);
    check('number_pad:-1: ^Y undoes', sameScreen(swapped.at(-1), plainA[1]));
}

console.log(failures ? `\n${failures} check(s) failed` : '\nall undo checks passed');
process.exitCode = failures ? 1 : 0;
