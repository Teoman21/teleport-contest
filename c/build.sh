#!/bin/bash
# c/build.sh — Compile NetHack (C + Lua) to plain JavaScript.
#
# Pipeline: the game's C (c/nethack, below) and ours (c/*.c) → emcc
# (clang → WebAssembly) → wasm2js (WebAssembly → JavaScript).  The
# output wasm2js/nethack-c.js is an ES module with no WebAssembly at run
# time: the wasm is translated to asm.js-style JavaScript.
#
# c/nethack is the Phase II reference NetHack (f08b2abe, NetHack 5.0.1
# work-in-progress) as this build compiles it: with the contest recorder's
# patches (nethack-c/patches) and our JavaScript-build changes, each marked
# #ifdef __EMSCRIPTEN__, applied; its include/config.h writes save files
# uncompressed and include/unixconf.h seeds from /dev/urandom, as the
# recorder's Linux build does.  It holds the files compiled (src, sys, win/tty),
# the headers (include) and the level and data Lua (dat).  The upstream
# checkout supplies the rest: Lua 5.5 itself (nhlua/lua).
#
# Because the C is the recorder's own C, the PRNG stream, the screen
# capture (nomux shadow buffer) and every game rule come out the same
# as in the C recordings.  js/engine.js drives it: keys in, one screen
# per input boundary out.
#
# Usage:
#   bash c/build.sh            # full build → wasm2js/nethack-c.js
#   bash c/build.sh prepare    # only create the source tree
#   bash c/build.sh link       # relink only (after c/jsglue.c edits)
#
# Env:
#   NETHACK_UPSTREAM  upstream NetHack f08b2abe, for Lua (default nethack-c/upstream)
#   NETHACK_DATADIR   installed data files from the native recorder build
#                     (default nethack-c/recorder/install/games/lib/nethackdir)
#   EMSDK             emsdk checkout (default .cache/emsdk)
#   BUILD_DIR         scratch dir (default .cache/jsbuild)
#   OPT               optimization flags (default -Oz)

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
UPSTREAM="${NETHACK_UPSTREAM:-$ROOT/nethack-c/upstream}"
DATADIR="${NETHACK_DATADIR:-$ROOT/nethack-c/recorder/install/games/lib/nethackdir}"
EMSDK="${EMSDK:-$ROOT/.cache/emsdk}"
B="${BUILD_DIR:-$ROOT/.cache/jsbuild}"
OPT="${OPT:--Oz}"   # smallest code: Phase II scores the added bytes
T="$B/tree"
# __DATE__/__TIME__ end up in the game's data; pin them (to the 5.0.0
# release, as the recorder pins its build date) so rebuilds are identical.
export SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-1777723200}"

LUAREL=nhlua/lua
if [ ! -f "$UPSTREAM/$LUAREL/src/lua.h" ]; then
    echo "[FAIL] NetHack f08b2abe with Lua not found at $UPSTREAM (set NETHACK_UPSTREAM; see CLAUDE.md)" >&2
    exit 1
fi

MODE="${1:-all}"   # all | prepare | link

# --- 1. source tree -------------------------------------------------------
if [ "$MODE" != link ]; then
echo "[1] source tree: $T"
rm -rf "$T"
mkdir -p "$T"
rsync -a --exclude='.git' --exclude='*.o' --exclude='*.a' "$UPSTREAM/" "$T/"
rsync -a "$ROOT/c/nethack/" "$T/"
fi
cp "$ROOT/c/jsglue.c" "$T/src/jsglue.c"   # always fresh, even in link mode
rm -f "$B/obj/nh/jsglue.o"
# the extension host (phase2/extensions/API.md), also ours
cp "$ROOT/c/ext.c" "$T/src/ext.c"
cp "$ROOT/c/ext.h" "$T/include/ext.h"
rm -f "$B/obj/nh/ext.o"
# Livesnap portable saves (phase2/state/FIELDS.md): export, import, and the
# ruleset keys generated from the kit's registry (c/gen-livesnap-tables.mjs)
for f in livesnap.c livesnap-import.c livesnap-tables.c; do
    cp "$ROOT/c/$f" "$T/src/$f"
    rm -f "$B/obj/nh/${f%.c}.o"
done
cp "$ROOT/c/livesnap-tables.h" "$T/include/livesnap-tables.h"
cp "$ROOT/c/livesnap.h" "$T/include/livesnap.h"
[ "$MODE" = prepare ] && exit 0

# --- 2. toolchain ----------------------------------------------------------
if ! command -v emcc >/dev/null 2>&1; then
    if [ -f "$EMSDK/emsdk_env.sh" ]; then
        # shellcheck disable=SC1091
        source "$EMSDK/emsdk_env.sh" >/dev/null 2>&1
    fi
fi
command -v emcc >/dev/null 2>&1 || { echo "[FAIL] emcc not found (install emsdk into $EMSDK)" >&2; exit 1; }

OBJ="$B/obj"
mkdir -p "$OBJ/lua" "$OBJ/nh"

# --- 3. Lua -----------------------------------------------------------------
LUASRC="$T/$LUAREL/src"
compile() {   # compile <src> <obj> <flags...>; skipped in link mode
    local src="$1" obj="$2"; shift 2
    if [ "$MODE" = link ] && [ -f "$obj" ]; then return 0; fi
    emcc $OPT "$@" -c "$src" -o "$obj"
}
echo "[3] Lua ($LUAREL)"
LUAOBJS=()
for c in lapi lcode lctype ldebug ldo ldump lfunc lgc llex lmem lobject \
         lopcodes lparser lstate lstring ltable ltm lundump lvm lzio \
         lauxlib lbaselib lcorolib ldblib liolib lmathlib loadlib loslib \
         lstrlib ltablib lutf8lib linit; do
    o="$OBJ/lua/$c.o"
    compile "$LUASRC/$c.c" "$o" -DLUA_USE_POSIX &
    LUAOBJS+=("$o")
done
wait

# --- 4. NetHack ---------------------------------------------------------------
echo "[4] NetHack"
# __APPLE__/__MACH__: the recorder was built on macOS; config1.h turns these
# into MACOS, which selects the same port behavior (PORT_ID "MacOS", config
# file lookup, unixconf.h choices) as the recordings.
# NO_TERMCAP_HEADERS: wintty.h declares the termcap calls itself; they are
# served by c/jsglue.c, and c/include/curses.h stands in for ncurses.
NHFLAGS=(-I"$T/include" -I"$LUASRC" -I"$ROOT/c/include" -DNOTPARMDECL
         -DNO_TIMED_DELAY -DNO_TERMCAP_HEADERS -D__APPLE__ -D__MACH__
         -Wno-everything)
SRCS=()
for f in "$T"/src/*.c; do
    case "$(basename "$f")" in
        tile.c|cppregex.c|pmatchregex.c) continue ;;
    esac
    SRCS+=("$f")
done
SRCS+=("$T/sys/share/ioctl.c" "$T/sys/share/unixtty.c" "$T/sys/share/posixregex.c"
       "$T/sys/unix/unixmain.c" "$T/sys/unix/unixunix.c" "$T/sys/unix/unixres.c"
       "$T/win/tty/getline.c" "$T/win/tty/termcap.c" "$T/win/tty/topl.c"
       "$T/win/tty/wintty.c")
NHOBJS=()
n=0
for f in "${SRCS[@]}"; do
    o="$OBJ/nh/$(basename "$f" .c).o"
    # compile from src/ with the same relative paths as the recorder's
    # Makefile, so __FILE__ in the PRNG log reads "o_init.c:89"
    case "$f" in
        "$T"/src/*) rel="${f#"$T"/src/}" ;;
        *)          rel="../${f#"$T"/}" ;;
    esac
    ( cd "$T/src" && compile "$rel" "$o" "${NHFLAGS[@]}" ) &
    NHOBJS+=("$o")
    n=$((n + 1))
    if [ $((n % 16)) -eq 0 ]; then wait; fi
done
wait

# --- 5. data files ------------------------------------------------------------
echo "[5] data files from $DATADIR"
D="$B/nethackdir"
rm -rf "$D"
mkdir -p "$D/save"
for f in "$DATADIR"/*; do
    name="$(basename "$f")"
    [ -f "$f" ] || continue
    # skip the binaries and the state the recorder harness clears before a
    # session (scripts/record-session.mjs clearStaleState; it keeps *.lua)
    case "$name" in
        *.lua) continue ;;   # from c/nethack/dat, below
        nethack|recover|record|xlogfile|logfile|livelog|paniclog|perm) continue ;;
        alock.*|block.*|bon*|*.0|*wizard*|*recorder*|*agent*) continue ;;
    esac
    cp "$f" "$D/$name"
done
cp "$ROOT"/c/nethack/dat/*.lua "$D/"
# empty score files, as the recorder harness leaves them before a session
: > "$D/record"; : > "$D/xlogfile"; : > "$D/logfile"; : > "$D/perm"
cp "$ROOT/c/sysconf" "$D/sysconf"

# --- 6. link -------------------------------------------------------------------
# One build, with Asyncify: the key read is an async JS call, so the game
# pauses whenever it wants a key and resumes when the driver (the Phase II
# adapter, or the browser page) hands it one.  jsglue.c is compiled with
# NH_JS_ASYNC for this.
LINKFLAGS=(-sWASM=0 -sMODULARIZE=1 -sEXPORT_ES6=1 -sEXPORT_NAME=createNetHack
    -sENVIRONMENT=web -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=33554432
    -sSTACK_SIZE=1048576 -sSUPPORT_LONGJMP=emscripten -sEXIT_RUNTIME=1
    -sFORCE_FILESYSTEM=1 -sEXPORTED_RUNTIME_METHODS=FS,ENV,callMain,UTF8ToString,HEAPU8,Asyncify,stackSave,stackRestore
    -sEXPORTED_FUNCTIONS=_main,_malloc,_free
    -sINVOKE_RUN=0 -sDYNAMIC_EXECUTION=0 --embed-file "$D@/nh"
    -sASYNCIFY=1 -sASYNCIFY_STACK_SIZE=262144)
NOGLUE=()
for o in "${NHOBJS[@]}"; do [ "$(basename "$o")" = jsglue.o ] || NOGLUE+=("$o"); done

# The undo history (js/undo.js) compares memory above the read-only data,
# which never changes; jsglue.c reports where that ends (js_rodata_end).
# The first link writes a linker map; jsglue.c is rebuilt with the end of
# .rodata from it and the game linked again.  Only a constant in code
# changes, so the layout is the same, which the second map confirms.
glue() {
    ( cd "$T/src" && emcc $OPT "${NHFLAGS[@]}" -DNH_JS_ASYNC -DNH_JS_RODATA_END="$1" \
        -c jsglue.c -o "$OBJ/jsglue-async.o" )
}
link_game() {
    rm -f "$B/nethack-c.mjs"
    emcc $OPT "${NOGLUE[@]}" "$OBJ/jsglue-async.o" "${LUAOBJS[@]}" -o "$B/nethack-c.mjs" \
        "${LINKFLAGS[@]}" -Wl,--Map="$B/link.map" 2>&1 | grep -v 'WASM=0 is deprecated' || true
    [ -f "$B/nethack-c.mjs" ] || { echo "[FAIL] link" >&2; exit 1; }
}
rodata_end() {   # map line: "<addr> <offset> <size> .rodata", in hex
    local addr off size name
    read -r addr off size name < <(grep -E '^ *[0-9a-f]+ +[0-9a-f]+ +[0-9a-f]+ +\.rodata$' "$B/link.map")
    echo $((16#$addr + 16#$size))
}

echo "[6] link (wasm2js + Asyncify)"
glue 0
link_game
RODATA_END=$(rodata_end)
glue "$RODATA_END"
link_game
if [ "$(rodata_end)" != "$RODATA_END" ]; then
    echo "[FAIL] .rodata moved between the two links" >&2
    exit 1
fi
echo "    read-only data ends at $RODATA_END"
cp "$B/nethack-c.mjs" "$ROOT/wasm2js/nethack-c.js"
ls -la "$ROOT/wasm2js/nethack-c.js"
echo "[ok] built wasm2js/nethack-c.js"
