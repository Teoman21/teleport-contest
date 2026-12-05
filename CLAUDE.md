# Teleport contest: NetHack → JavaScript port (Phase II)

Fork of `davidbau/teleport-contest` (category: **transpiled**). Phase I is
over: 100/100 sessions, tied first; our **Phase I checkpoint is `552da28`**
(tag `phase1/Teoman21`). Never rebase, squash or force-push at or before it:
a revision whose history lacks it is not scored. Phase II deadline:
**Jan 1, 2027, 00:00 UTC**; the judge checks new revisions every 8 hours
(`mazesofmenace.ai/leaderboard/phase2/data.json`). The kit is the
`phase2/` directory (merge `upstream/phase2`); `phase2/README.md` is the
contract.

## Scoring (phase2/README.md)
- Correctness 0–100: Base parity, Extension (Quendor), Livesnap saves,
  Undo/redo, 25 each.
- × maintainability (Delta Efficiency 0–50 + Diff Readability 0–50) / 100.
- Delta Efficiency counts **added normalized bytes** in `"sources"` since
  the checkpoint (a line diff; deletions are free): 50 up to 256 KiB, then
  50 × (262144/B)^0.25. Our compiled engine is a few multi-megabyte lines,
  so any rebuild re-adds the whole file (~10 MB ≈ 20/50). Keep it small
  (`-Oz`, one build); keep our own JS lean and readable.
- Diff Readability is Haiku answering 200 questions about the `"sources"`
  diff (comments stripped, $0.005 a try): 100 on Livesnap, Undo and
  Extension, 100 "upstream" ones on how the updated game plays. So
  `"sources"` lists the C behind the engine too: ours (`c/*.c`, `*.h`,
  build.sh) and the game's (`c/nethack`): without it the readers see only
  the compiled file. Keep our C plain and its names telling.
- `node phase2/score-diff.mjs 552da2833656157b233e8243a325ae86def01457`
  computes it for HEAD (commit first).

## How this port works
The game is the reference C, compiled to plain JavaScript
(`docs/METHOD.md` has the Phase I story):

- `c/nethack/`: the game's C as the build compiles it: the Phase II
  reference NetHack (`f08b2abe`) with the recorder patches
  (`nethack-c/patches/` 001–010) and our JavaScript-build changes (each
  marked `#ifdef __EMSCRIPTEN__`) applied; `src`, `include`, the `sys` and
  `win/tty` files compiled, and the level Lua (`dat`).
- `c/build.sh`: `c/nethack` + our C + Lua 5.5 (from the upstream checkout's
  `nhlua/lua`), compiled by emcc → wasm2js with Asyncify into **one** file,
  `wasm2js/nethack-c.js`. No WebAssembly at run time. Reproducible: the build
  clock is pinned (`SOURCE_DATE_EPOCH`).
- `c/jsglue.c`: key reads (async), screen frames to JS (with the turn and
  the command-boundary flag that `parse()` in cmd.c sets), the
  xterm-256color termcap table, `localtime`/`mktime` (fixed-offset zone
  from `NETHACK_TZOFFSET`, else America/New_York), macOS stubs.
- `js/engine.js`: `NethackEngine`, the recorder's environment and one
  Phase II observation per key (phase, turn, screen, rng,
  animationFrames). `js/screen.js` decodes a captured frame into
  `{ cells, cursor }`.
- `js/undo.js`: undo and redo (phase2/UNDO.md). A history point is the
  engine's memory and the game's files at a command boundary; each move
  keeps the 4 KB pages and files it changed (before and after). Undo writes
  "before" pages back, redo "after" pages forward; nothing is replayed.
  The parked C stack (`Asyncify.currData`) and stack pointer are restored
  with the point. The scan starts at the end of `.rodata`
  (`js_rodata_end()`, from the linker map: build.sh links twice) and stops
  at `sbrk(0)`. Key rules (^Z / ^Y, counts, `#undo N`, cancel, conduct) are
  in `UndoSession`; the C hands each finished `#` line to it
  (`js_ext_cmd`, getline.c) and prints the undo conduct (insight.c).
- Livesnap (phase2/state/FIELDS.md): `c/livesnap.c` writes the record's
  bundle from the C structures (the current level live, other levels as
  they were left, kept by goto_level); `c/livesnap-import.c` rebuilds a
  game from one in place of a save file (unixmain.c), then resumes at the
  command boundary (allmain.c `livesnap_resume_moveloop`). Ruleset keys:
  `c/livesnap-tables.{h,c}` from `node c/gen-livesnap-tables.mjs`.
  `js/livesnap.js`: the session envelope, the module extension, schema
  defaults filled in before import, and the config check that refuses a
  record. Function statics a record carries are kept at file scope in the
  JS build (`#define x livesnap_x` at each site).
- `c/ext.c` + `js/extensions.js`: the JavaScript extension host
  (phase2/extensions/API.md; Quendor). Module types are appended after
  NUMMONS / NUM_OBJECTS (`EXT_NMONS`, `EXT_NOBJS`; room for
  `EXT_MAX_MONS`/`EXT_MAX_OBJS` in config.h), so any C loop that stops
  at the base game's last type misses them (wishes, ^G, name lookups).
  Hooks are dispatched only when a module listens, so a game without
  modules draws no extra random numbers. Door lines go through
  `DOOR_MSG(x, y, action, command, call)`: it marks the next pline, and
  `vpline` hands that line to `door_message`, which may replace it.
  Literal "Sokoban" texts use `ext_branch_noun()` / `ext_branch_title()`.
- `phase2-adapter.mjs`: the judge's entry (`createSession`, `step`,
  `exportLivesnap`, `close`, `importLivesnap`).
- `js/play.js` + `js/allmain.js` + `index.html`: browser play on the same
  engine.

## Hard rules
- Never edit `js/isaac64.js`, `js/terminal.js`, `js/storage.js`, or
  anything in `frozen/` or `phase2/` (the kit).
- Plain ES modules; Node 25 and Chrome; no WebAssembly. The judge's sandbox
  allows reads only of `"sources"` (`js/`), the adapter, `package.json`
  and `phase2/`; no file writes, network, child processes or workers;
  60 s per scored session, 768 MiB heap. Files between games go through
  `context.storage`.
- No session-specific code: nothing keyed on seeds, names or recorded output.

## Build
- Needs emsdk in `.cache/emsdk` (gitignored): download
  `https://codeload.github.com/emscripten-core/emsdk/tar.gz/refs/heads/main`,
  then `./emsdk install latest`.
- Needs the Phase II C source (`nethack-c/upstream` at `f08b2abe`, or the
  tarball `https://codeload.github.com/davidbau/NetHack/tar.gz/f08b2abe387955a52602b0e2e9495f402bd9b703`)
  and the native Phase II recorder's data files
  (`bash nethack-c/build-recorder.sh`). Env: `NETHACK_UPSTREAM`,
  `NETHACK_DATADIR`.
- `bash c/build.sh` (≈30 s); `bash c/build.sh link` relinks only.
- To change the game's C, edit `c/nethack/` and rebuild. Mark JS-build
  changes with `#ifdef __EMSCRIPTEN__` and a comment.

## The work loop
1. `node scripts/phase2-local-score.mjs`: plays the 30 sessions in
   `tests/phase2-sessions/` (recorded with the local Phase II recorder by
   `scripts/phase2-local-sessions.mjs`: every role, fixed time zones,
   account names, wizard mode, save/restore chains) through the adapter
   and compares every screen, animation frame and PRNG call. 30/30 pass.
2. `node scripts/phase2-undo-test.mjs`: undo/redo checks against the game
   itself (A B C D E F, #undo 5, B C G == A B C G; counts, number pad,
   cancel, conduct, history limit, level changes). All pass.
3. `node scripts/phase2-livesnap-test.mjs`: the kit's two example saves,
   exported and compared as the judge compares, then reloaded (export,
   import, export again). Both pass. `scripts/phase2-livesnap-stress.mjs`
   reloads the 30 local sessions at many boundaries and plays on from each
   (178/178 at every 25 keys).
4. `node phase2/run-example.mjs`: the kit's worked example (all four
   features). It stops at screen 161, a Quendor frame (a hidden cave spider
   after the box slides back) that our uninterrupted game shows the same way.
5. A mismatch means the environment differs from the recorder's: clock,
   terminal, files, options, capture timing.

## Parity notes (each one was a real mismatch)
- ISAAC64 key: the recorder is LP64, so `init_isaac64` widens the seed to 8
  bytes; `#version` reports `I32LP64`. Seeds keep 64 bits (`strtoull`).
- Phase II sessions carry `tzOffset`; the recorder plays them in a fixed
  `Etc/GMT±N` zone (no daylight saving). Phase I's recordings needed the
  America/New_York rules with `time()` pinned in daylight time.
- `HOME` is the directory of `configfile_path` (default
  `/home/rodney/.nethackrc`); `unix_username` sets `USER`/`LOGNAME`.
- The recorder passes `-d <install dir>`; save files are uncompressed (the
  recorder build comments out `COMPRESS` in config.h; so does ours).
- `OPTIONS=mods:...` is a host option (extensions) the C does not know: the
  engine takes it out of the rc, keeping the line count.
- The recorder's sysconf sets `GREPPATH=/usr/bin/grep`, which the game
  checks exists; our file system has none, so `c/sysconf` leaves it out.
- The Phase II reference build is a Linux one: `#version` names
  /dev/urandom as the seed source (phase2/example). `c/build.sh` and
  `nethack-c/build-recorder.sh` both set DEV_RANDOM so (macOS picks
  /dev/random); the local sessions were re-recorded with it.
- Phase II recordings include upstream's `nomux_reset_raw_mode()` (Phase I's
  predated it).

## C reference and recorder
- Record a session from a recipe: `node scripts/record-session.mjs
  in.session.json out.session.json` (env `NETHACK_BINARY`,
  `NETHACK_INSTALL`).
- `tests/sessions/` and `sessions/` are Phase I (5.0.0) recordings; they
  no longer match the Phase II engine, by design.
