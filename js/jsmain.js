// jsmain.js — module entry for the browser page (index.html).
//
// The game is the reference NetHack C compiled to JavaScript (wasm2js/nethack-c.js,
// built by c/build.sh) and driven by js/engine.js.  The Phase II judge
// enters through phase2-adapter.mjs at the repository root; the page plays
// through NethackGame (js/play.js).

export { NethackGame } from './play.js';
