/* ext.c — the C side of the Phase II JavaScript extension host.
 *
 * phase2/extensions/API.md defines the interface: an extension module
 * (JavaScript) adds object, monster and artifact types, replaces the
 * Sokoban branch with levels of its own, listens to game events and calls
 * operations on the game.  js/extensions.js loads the modules and builds
 * each one's `api`; this file is what that `api` reaches inside NetHack:
 *
 *   1. the module listing, the `?` selector and the #version line;
 *   2. loading the enabled modules when a game starts;
 *   3. the module types, appended to mons[], objects[] and artilist[];
 *   4. the replacement branch: dungeon.lua's Sokoban entry, the names the
 *      game prints for it, and the level builders, which run where a
 *      level's .lua script would and reach des.* through NetHack's Lua;
 *   5. map descriptions;
 *   6. each module's saved state (api.state), kept here in game memory so
 *      that undo and saves carry it;
 *   7. hooks: NetHack calls ext_hook_*() at the places API.md names, and
 *      the listeners run in JavaScript while the game waits;
 *   8. the operations (api.*), exported to JavaScript as ext_op_*().
 *
 * Calls between the two sides: C asks JavaScript through EM_JS functions
 * (js_ext_*), synchronous ones for data and Asyncify ones (EM_ASYNC_JS)
 * for anything that runs module code, which may prompt and so read keys.
 * JavaScript calls the exported ext_* functions; js/extensions.js wraps
 * those that can read keys so that the game can pause inside them too.
 * Structured results go back as JSON text (ext_json()).
 *
 * Nothing here runs unless a module is configured: an ordinary game takes
 * none of these paths.
 */

#include "hack.h"
#include "sp_lev.h"
#include "wintty.h"
#include <emscripten.h>

#define EXT_MAX_MODULES 8
#define EXT_MAX_LEVELS 5

/* ---- the JavaScript side (js/extensions.js, Module.nhExt) ------------- */

EM_JS(int, js_ext_count, (void), {
    return Module.nhExt ? Module.nhExt.count() : 0;
});
EM_JS(char *, js_ext_listing, (int i, int what), {
    return Module.nhExt.cString(Module.nhExt.listing(i, what));
});
EM_JS(void, js_ext_select, (const char *picked), {
    Module.nhExt.select(UTF8ToString(picked));
});
EM_ASYNC_JS(int, js_ext_load, (void), {
    return await Module.nhExt.load();
});
EM_ASYNC_JS(int, js_ext_build, (const char *level), {
    return await Module.nhExt.build(UTF8ToString(level));
});
EM_ASYNC_JS(int, js_ext_callback, (int id), {
    return await Module.nhExt.callback(id);
});
EM_ASYNC_JS(int, js_ext_event, (const char *event, const char *payload), {
    return await Module.nhExt.dispatch(UTF8ToString(event), UTF8ToString(payload));
});
EM_JS(char *, js_ext_query, (const char *what, int x, int y), {
    return Module.nhExt.cString(Module.nhExt.query(UTF8ToString(what), x, y));
});
EM_JS(void, js_ext_resume, (const char *saved), {
    const s = JSON.parse(UTF8ToString(saved));
    Module.nhExt.resume(s.modules, s.moduleState);
});

/* What js/extensions.js answers for a hook (Module.nhExt.dispatch) is
   one of ext.h's EXT_PASS (no listener ended the loop), EXT_TRUE,
   EXT_FALSE, EXT_HANDLED (cmd_before), EXT_USED_UP (object_used) or
   EXT_STRING (door_message; the text is in ext_json()). */

/* ---- JSON out --------------------------------------------------------- */

static char *jbuf;
static size_t jlen, jcap;

static void
json_emit(const char *s)
{
    size_t n = strlen(s);

    if (jlen + n + 1 > jcap) {
        jcap = (jlen + n + 1) * 2;
        jbuf = (char *) realloc(jbuf, jcap);
    }
    memcpy(jbuf + jlen, s, n + 1);
    jlen += n;
}

static void
json_reset(void)
{
    jlen = 0;
    json_emit("");
}

static void
json_int(long v)
{
    char b[32];

    Sprintf(b, "%ld", v);
    json_emit(b);
}

static void
json_string(const char *s)
{
    char b[8];

    if (!s) {
        json_emit("null");
        return;
    }
    json_emit("\"");
    for (; *s; s++) {
        unsigned char c = (unsigned char) *s;

        if (c == '"' || c == '\\') {
            b[0] = '\\', b[1] = c, b[2] = 0;
        } else if (c < 0x20) {
            Sprintf(b, "\\u%04x", c);
        } else {
            b[0] = c, b[1] = 0;
        }
        json_emit(b);
    }
    json_emit("\"");
}

/* key:value pairs; `first` decides the comma */
static void
json_key(const char *k, boolean first)
{
    if (!first)
        json_emit(",");
    json_string(k);
    json_emit(":");
}
#define field_int(k, v) (json_key(k, FALSE), json_int((long) (v)))
#define field_bool(k, v) (json_key(k, FALSE), json_emit((v) ? "true" : "false"))
#define field_str(k, v) (json_key(k, FALSE), json_string(v))

/* The last JSON text built, for JavaScript to read. */
EMSCRIPTEN_KEEPALIVE const char *
ext_json(void)
{
    return jbuf ? jbuf : "null";
}

/* ---- 1. the listing, the selector, the #version line ------------------- */

int ext_selector_armed = 0;   /* set around the startup prompts */
boolean ext_cmd_handled = FALSE;      /* cmd_before answered "handled" */

int
ext_configured(void)
{
    return js_ext_count();
}

/* `?` at "Who are you?" or "Shall I pick ...": the Game extensions page.
   The screen is put back exactly as it was (the nomux shadow buffer holds
   what the terminal shows). */
extern nomux_cell nomux_buf[24][80];

int
ext_selector(void)
{
    nomux_cell saved[24][80];
    int cx = ttyDisplay->curx, cy = ttyDisplay->cury;
    int i, n = ext_configured(), npicks;
    winid win;
    menu_item *picks = 0;
    anything any;
    char picked[3 * EXT_MAX_MODULES + 1];

    if (!n)
        return 0;
    ext_selector_armed = 0;
    ext_history_answer('?'); /* at "Shall I pick", a yn prompt */
    memcpy(saved, nomux_buf, sizeof saved);
    term_clear_screen();
    win = create_nhwindow(NHW_MENU);
    start_menu(win, MENU_BEHAVE_STANDARD);
    any = cg.zeroany;
    add_menu_str(win, "Selected extensions are enabled for this game.");
    add_menu_str(win, "");
    for (i = 0; i < n; i++) {
        char *name = js_ext_listing(i, 0), *desc = js_ext_listing(i, 1),
             line[BUFSZ];

        any.a_int = i + 1;
        add_menu(win, &nul_glyphinfo, &any, i < 26 ? 'a' + i : 0, 0,
                 ATR_NONE, NO_COLOR, name,
                 *js_ext_listing(i, 2) == 'y' ? MENU_ITEMFLAGS_SELECTED
                                              : MENU_ITEMFLAGS_NONE);
        if (*desc) {
            Snprintf(line, sizeof line, "    %s", desc);
            add_menu_str(win, line);
        }
        free(name), free(desc);
    }
    end_menu(win, "Enable which game extensions?");
    npicks = select_menu(win, PICK_ANY, &picks);
    destroy_nhwindow(win);
    if (npicks >= 0) {
        picked[0] = 0;
        for (i = 0; i < npicks; i++)
            Sprintf(eos(picked), "%d,", picks[i].item.a_int - 1);
        js_ext_select(picked);
    }
    free(picks);
    memcpy(nomux_buf, saved, sizeof saved);
    tty_curs(BASE_WINDOW, cx + 1, cy);
    ext_selector_armed = 1;
    return 1;
}

/* "Extensions: Quendor 5" under the #version banner, or null */
char *
ext_version_line(void)
{
    static char line[BUFSZ];
    char *s;

    if (!ext_configured())
        return 0;
    s = js_ext_listing(-1, 3);
    Strcpy(line, s);
    free(s);
    return *line ? line : 0;
}

/* ---- 2. loading ------------------------------------------------------- */

boolean ext_loaded = FALSE;   /* the enabled modules are installed */
boolean ext_exiting = FALSE;  /* nh_terminate() has begun */

/* The game is ending: a hook that made the call that ended it (the hero
   died inside api.hurtle, say) must never resume. */
EMSCRIPTEN_KEEPALIVE int
ext_op_exiting(void)
{
    return ext_exiting;
}

/* newgame(), before anything is made; restore, before the save is read */
void
ext_load_modules(void)
{
    if (ext_loaded || !ext_configured())
        return;
    if (js_ext_load() < 0)
        panic("extension modules failed to load");
    ext_loaded = TRUE;
}

/* ---- 3. module types -------------------------------------------------- */

int ext_nobjs = 0, ext_nmons = 0, ext_narts = 0;

struct ext_otype {
    char id[64];
    short like;            /* the native type it copies */
    char fixed[81];        /* a fixture's refusal line, else "" */
    boolean holds;         /* holds: false makes a box that holds nothing */
    boolean invokable;
    int module;
} ext_otypes[EXT_MAX_OBJS];

struct ext_mtype {
    char id[64];
    short like;
    char killer[41];
    int module;
} ext_mtypes[EXT_MAX_MONS];

struct ext_atype {
    char id[64];
    int artinum;           /* its artilist[] index */
    boolean identified;
    int module;
} ext_atypes[EXT_MAX_ARTS];

/* mons[] and objects[] keep room after the native types (monst.c,
   objects.c, decl.c); artilist[] in artifact.c (ext_add_artilist). */

/* A native object type by the name the game prints it with. */
EMSCRIPTEN_KEEPALIVE int
ext_find_native_object(const char *name)
{
    int i;

    for (i = FIRST_OBJECT; i < NUM_OBJECTS; i++) {
        const char *nm = OBJ_NAME(objects[i]);

        if (!nm)
            continue;
        if (!strcmp(nm, name) || !strcmp(simple_typename(i), name))
            return i;
    }
    return -1;
}

/* A native monster type by its name (any gender's form). */
EMSCRIPTEN_KEEPALIVE int
ext_find_native_monster(const char *name)
{
    int i, g;

    for (i = LOW_PM; i < NUMMONS; i++)
        for (g = 0; g < NUM_MGENDERS; g++)
            if (mons[i].pmnames[g] && !strcmp(mons[i].pmnames[g], name))
                return i;
    return -1;
}

/* API.md "What like names": native types a module type may not be like */
EMSCRIPTEN_KEEPALIVE int
ext_object_like_refused(int otyp)
{
    int oclass = objects[otyp].oc_class;

    return (oclass == SPBOOK_CLASS && otyp != SPE_NOVEL)
           || oclass == COIN_CLASS || oclass == VENOM_CLASS
           || otyp == HEAVY_IRON_BALL || otyp == IRON_CHAIN;
}

EMSCRIPTEN_KEEPALIVE int
ext_monster_like_refused(int mndx)
{
    return (mons[mndx].geno & G_UNIQ) != 0;
}

/* artifact names are unique, compared ignoring case */
EMSCRIPTEN_KEEPALIVE int
ext_artifact_name_taken(const char *name)
{
    int i;

    for (i = 1; i <= NROFARTIFACTS + ext_narts; i++)
        if (!strcmpi(artiname(i), name))
            return 1;
    return 0;
}

/* A module type by its id ("quendor:grue"): index or -1 */
int
ext_object_by_id(const char *id)
{
    int i;

    for (i = 0; i < ext_nobjs; i++)
        if (!strcmp(ext_otypes[i].id, id))
            return NUM_OBJECTS + i;
    return -1;
}

int
ext_monster_by_id(const char *id)
{
    int i;

    for (i = 0; i < ext_nmons; i++)
        if (!strcmp(ext_mtypes[i].id, id))
            return NUMMONS + i;
    return -1;
}

/* API.md "Types made like a native one": copy, then override.  -1 leaves
   a field as the prototype has it. */
EMSCRIPTEN_KEEPALIVE int
ext_add_object(int module, const char *id, int like, const char *name,
               int weight, int cost, int material, int invokable,
               const char *fixed, int holds)
{
    int otyp = NUM_OBJECTS + ext_nobjs;
    struct ext_otype *t;
    struct objclass *oc;

    if (ext_nobjs >= EXT_MAX_OBJS)
        return -1;
    t = &ext_otypes[ext_nobjs++];
    Strcpy(t->id, id);
    t->like = like;
    Strcpy(t->fixed, fixed);
    t->holds = holds;
    t->invokable = invokable;
    t->module = module;

    oc = &objects[otyp];
    *oc = objects[like];
    oc->oc_name_idx = otyp;
    oc->oc_descr_idx = otyp;
    obj_descr[otyp].oc_name = dupstr(name);
    obj_descr[otyp].oc_descr = 0;
    oc->oc_uname = 0;
    oc->oc_name_known = 1;
    oc->oc_encountered = 1;
    oc->oc_prob = 0;
    oc->oc_unique = 0;
    if (weight >= 0)
        oc->oc_weight = weight;
    if (cost >= 0)
        oc->oc_cost = cost;
    if (material >= 0)
        oc->oc_material = material;
    if (oc->oc_class == WAND_CLASS)
        oc->oc_dir = NODIR;
    return otyp;
}

/* attacks: 6 x {aatyp, adtyp, damn, damd}, or null for the prototype's;
   resists: a mask, or -1; diet: -1, or the M1 food bits to set */
EMSCRIPTEN_KEEPALIVE int
ext_add_monster(int module, const char *id, int like, const char *name,
                int level, int speed, int ac, int mr, int align, int weight,
                int nutrition, int flying, int breathless, int no_corpse,
                long diet, int resists, const char *killer, int sound,
                int color, const int *attacks)
{
    int mndx = NUMMONS + ext_nmons, i;
    struct ext_mtype *t;
    struct permonst *pm;

    if (ext_nmons >= EXT_MAX_MONS)
        return -1;
    t = &ext_mtypes[ext_nmons++];
    Strcpy(t->id, id);
    t->like = like;
    Strcpy(t->killer, killer);
    t->module = module;

    pm = &mons[mndx];
    memcpy((genericptr_t) pm, (genericptr_t) &mons[like], sizeof *pm);
    *(enum monnums *) &pm->pmidx = (enum monnums) mndx;
    pm->pmnames[MALE] = pm->pmnames[FEMALE] = 0;
    pm->pmnames[NEUTRAL] = dupstr(name);
    if (level >= 0)
        pm->mlevel = level;
    if (speed >= 0)
        pm->mmove = speed;
    if (ac != -99)
        pm->ac = ac;
    if (mr >= 0)
        pm->mr = mr;
    if (align != -99)
        pm->maligntyp = align;
    if (weight >= 0)
        pm->cwt = weight;
    if (nutrition >= 0)
        pm->cnutrit = nutrition;
    pm->geno = (pm->geno & ~G_GENO) | G_NOGEN;
    if (no_corpse >= 0)
        pm->geno = no_corpse ? (pm->geno | G_NOCORPSE)
                             : (pm->geno & ~G_NOCORPSE);
    if (attacks)
        for (i = 0; i < NATTK; i++) {
            pm->mattk[i].aatyp = attacks[4 * i];
            pm->mattk[i].adtyp = attacks[4 * i + 1];
            pm->mattk[i].damn = attacks[4 * i + 2];
            pm->mattk[i].damd = attacks[4 * i + 3];
        }
    if (resists >= 0)
        pm->mresists = resists;
    if (flying >= 0)
        pm->mflags1 = flying ? (pm->mflags1 | M1_FLY) : (pm->mflags1 & ~M1_FLY);
    if (breathless >= 0)
        pm->mflags1 = breathless ? (pm->mflags1 | M1_BREATHLESS)
                                 : (pm->mflags1 & ~M1_BREATHLESS);
    if (diet >= 0)
        pm->mflags1 = (pm->mflags1 & ~(M1_CARNIVORE | M1_HERBIVORE
                                        | M1_METALLIVORE))
                      | (unsigned long) diet;
    if (sound >= 0)
        pm->msound = sound;
    if (color >= 0)
        pm->mcolor = color;
    pm->difficulty = mstrength(pm);
    svm.mvitals[mndx].mvflags = pm->geno & G_NOCORPSE;
    return mndx;
}

EMSCRIPTEN_KEEPALIVE int
ext_add_artifact(int module, const char *id, int otyp, const char *name,
                 long cost, int identified)
{
    struct ext_atype *t;
    int artinum;

    if (ext_narts >= EXT_MAX_ARTS)
        return -1;
    artinum = ext_add_artilist((short) otyp, dupstr(name), cost);
    if (artinum < 0)
        return -1;
    t = &ext_atypes[ext_narts++];
    Strcpy(t->id, id);
    t->artinum = artinum;
    t->identified = identified;
    t->module = module;
    return artinum;
}

EMSCRIPTEN_KEEPALIVE int
ext_object_index(const char *id)
{
    return ext_object_by_id(id);
}

/* the module type behind an index, or null */
struct ext_otype *
ext_otype(int otyp)
{
    return (otyp >= NUM_OBJECTS && otyp < NUM_OBJECTS + ext_nobjs)
               ? &ext_otypes[otyp - NUM_OBJECTS] : 0;
}

struct ext_mtype *
ext_mtype(int mndx)
{
    return (mndx >= NUMMONS && mndx < NUMMONS + ext_nmons)
               ? &ext_mtypes[mndx - NUMMONS] : 0;
}

/* Drawn as the type it is like: what_mon()/what_obj() (display.h). */
int
ext_glyph_mon(int mndx)
{
    struct ext_mtype *t = ext_mtype(mndx);

    return t ? t->like : mndx;
}

int
ext_glyph_obj(int otyp)
{
    struct ext_otype *t = ext_otype(otyp);

    return t ? t->like : otyp;
}

/* the native type a module monster type is like */
int
ext_like_mndx(int mndx)
{
    struct ext_mtype *t = ext_mtype(mndx);

    return t ? t->like : mndx;
}

/* The i-th added type of a kind (0 objects, 1 monsters, 2 artifacts), in
   registration order: its otyp, mndx or artifact number, else -1. */
int
ext_added_type(int kind, int i)
{
    if (i < 0)
        return -1;
    return kind == 0 ? (i < ext_nobjs ? NUM_OBJECTS + i : -1)
           : kind == 1 ? (i < ext_nmons ? NUMMONS + i : -1)
           : (i < ext_narts ? ext_atypes[i].artinum : -1);
}

/* a module artifact's number by its id ("<namespace>:<name>"), or 0 */
int
ext_artifact_by_key(const char *id)
{
    int i;

    for (i = 0; i < ext_narts; i++)
        if (!strcmp(ext_atypes[i].id, id))
            return ext_atypes[i].artinum;
    return 0;
}

static const char *
artifact_id(int artinum)
{
    int i;

    for (i = 0; i < ext_narts; i++)
        if (ext_atypes[i].artinum == artinum)
            return ext_atypes[i].id;
    return 0;
}

/* ---- 4. the replacement branch ---------------------------------------- */

struct ext_branch {
    boolean active;
    int module;
    char name[41];            /* definition.displayName */
    char rules[41];           /* definition.rulesName, or "" */
    int nlevels;
    char ids[EXT_MAX_LEVELS][33];
    char names[EXT_MAX_LEVELS][41];
} replacement_branch;

EMSCRIPTEN_KEEPALIVE void
ext_set_branch(int module, const char *name, const char *rules)
{
    replacement_branch.active = TRUE;
    replacement_branch.module = module;
    Strcpy(replacement_branch.name, name);
    Strcpy(replacement_branch.rules, rules);
    replacement_branch.nlevels = 0;
}

EMSCRIPTEN_KEEPALIVE void
ext_add_branch_level(const char *id, const char *name)
{
    if (replacement_branch.nlevels >= EXT_MAX_LEVELS)
        return;
    Strcpy(replacement_branch.ids[replacement_branch.nlevels], id);
    Strcpy(replacement_branch.names[replacement_branch.nlevels], name);
    replacement_branch.nlevels++;
}

boolean
ext_branch_active(void)
{
    return replacement_branch.active;
}

/* init_dungeons(): rewrite dungeon.lua's Sokoban entry (API.md "Replacing
   Sokoban during dungeon setup") in the Lua state that read it. */
void
ext_rewrite_dungeon(lua_State *L)
{
    char code[2048];
    int i, n = replacement_branch.nlevels;

    if (!replacement_branch.active)
        return;
    Strcpy(code, "for i, d in ipairs(dungeon) do if d.name == 'Sokoban' then "
                 "dungeon[i] = { name = 'Sokoban', base = ");
    Sprintf(eos(code), "%d, alignment = 'neutral', flags = { 'mazelike' }, "
                       "entry = -1, levels = {", n);
    for (i = 0; i < n; i++)
        Sprintf(eos(code), " { name = '%s', base = %d },", replacement_branch.ids[i],
                n - i);
    Strcat(code, " } } end end");
    if (luaL_loadstring(L, code) != LUA_OK || lua_pcall(L, 0, 0, 0) != LUA_OK)
        panic("extension branch: %s", lua_tostring(L, -1));
}

static boolean
in_branch(d_level *lev)
{
    return replacement_branch.active && In_sokoban(lev);
}

/* The branch level's index in definition.levels (entry = 0), or -1. */
int
ext_level_index(d_level *lev)
{
    int i;

    if (!in_branch(lev))
        return -1;
    i = replacement_branch.nlevels - lev->dlevel;
    return (i >= 0 && i < replacement_branch.nlevels) ? i : -1;
}

const char *
ext_level_id(d_level *lev)
{
    int i = ext_level_index(lev);

    return i < 0 ? 0 : replacement_branch.ids[i];
}

static int
level_by_id(const char *id)
{
    int i;

    for (i = 0; i < replacement_branch.nlevels; i++)
        if (!strcmp(replacement_branch.ids[i], id))
            return i;
    return -1;
}

/* init_dungeons(), once the branch is found by its name "Sokoban"
   (sokoban_dnum): from here on the game names it by its displayName
   wherever it prints a dungeon's name. */
void
ext_name_branch(void)
{
    if (!replacement_branch.active)
        return;
    (void) strncpy(svd.dungeons[sokoban_dnum].dname, replacement_branch.name,
                   sizeof svd.dungeons[sokoban_dnum].dname - 1);
    /* its top level ends the branch, as soko1 ends Sokoban */
    sokoend_level.dnum = sokoban_dnum;
    sokoend_level.dlevel = 1;
}

/* The branch's name before a noun: "The Foo walls", "2nd Foo level". */
const char *
ext_branch_noun(void)
{
    const char *s = replacement_branch.active ? replacement_branch.name : "Sokoban";

    return !strncmp(s, "The ", 4) ? s + 4 : s;
}

/* The branch's name in a sentence ("entered Quendor"): its displayName,
   with a leading "The " lowered as NetHack lowers dungeon names. */
const char *
ext_branch_title(void)
{
    static char b[BUFSZ];

    Strcpy(b, replacement_branch.active ? replacement_branch.name : "Sokoban");
    if (!strncmp(b, "The ", 4))
        b[0] = 't';
    return b;
}

/* The branch's name for its boulder rules in #conduct (rulesName), or 0. */
const char *
ext_rules_name(void)
{
    return (replacement_branch.active && *replacement_branch.rules) ? replacement_branch.rules : 0;
}

/* The module's conducts still kept, one "You have been ..." completion per
   line (definition.conducts); the caller frees it. */
char *
ext_kept_conducts(void)
{
    return replacement_branch.active ? js_ext_query("conducts", 0, 0) : 0;
}

/* Whether a visited branch level is solved, for #overview: its
   completionState is true in module state.  Elsewhere, NetHack's flag. */
boolean
ext_level_solved(d_level *lev, boolean native)
{
    int i = ext_level_index(lev);
    char *s;
    boolean solved;

    if (i < 0)
        return native;
    s = js_ext_query("solved", i, 0);
    solved = (*s == 'y');
    free(s);
    return solved;
}

/* What waterbody_name() calls a moat square of a branch level that
   declares waterNames: the first entry whose area holds it, in buf. */
boolean
ext_water_name(coordxy x, coordxy y, char *buf)
{
    char *s;
    boolean named;

    if (ext_level_index(&u.uz) < 0)
        return FALSE;
    s = js_ext_query("water", x, y);
    named = (*s != '\0');
    if (named)
        Strcpy(buf, s);
    free(s);
    return named;
}

/* A level's label in the wizard menus: its displayName. */
const char *
ext_proto_name(const char *proto)
{
    int i = replacement_branch.active ? level_by_id(proto) : -1;

    return i < 0 ? proto : replacement_branch.names[i];
}

/* ---- 4b. level builders ----------------------------------------------- */

static lua_State *build_L = 0;    /* the coder's Lua state, during build */
struct obj *ext_last_obj = 0;     /* set by lspo_object, lspo_monster */
struct monst *ext_last_mon = 0;

/* The modules' wrapper for a JavaScript function passed to des.* (a
   container's contents, a monster's inventory): __ext_cb(id). */
static int
l_ext_callback(lua_State *L)
{
    int id = (int) luaL_checkinteger(L, 1);

    if (js_ext_callback(id) < 0)
        nhl_error(L, "extension callback failed");
    return 0;
}

/* load_lua(): a branch level's builder runs in place of its script, after
   nhl_init() has run nhlib.lua. */
boolean
ext_build_level(lua_State *L, const char *file)
{
    lua_State *outer = build_L;
    char name[BUFSZ];
    int ok;

    /* makemaz() asks for "<id>.lua" */
    Strcpy(name, file);
    if (strlen(name) > 4 && !strcmp(eos(name) - 4, ".lua"))
        *(eos(name) - 4) = '\0';
    if (!replacement_branch.active || level_by_id(name) < 0)
        return FALSE;
    build_L = L;
    lua_register(L, "__ext_cb", l_ext_callback);
    ok = js_ext_build(name);
    build_L = outer;
    if (ok < 0)
        panic("extension level builder for '%s' failed", name);
    return TRUE;
}

/* api.des.*: Lua text made by js/extensions.js, run in the builder's
   state (or a runtime one).  kind 1: the result is the view of the
   object made, 2: of the monster made. */
static void put_object(struct obj *);
static void put_monster(struct monst *);

static int run_des(lua_State *, const char *);
extern lua_State *ext_runtime_lua(void);   /* nhlua.c */

EMSCRIPTEN_KEEPALIVE int
ext_op_des(const char *code, int kind)
{
    ext_last_obj = 0;
    ext_last_mon = 0;
    if (build_L) {
        if (run_des(build_L, code) < 0)
            return -1;
    } else {
        /* During play: map origin (0, 0), the whole map, no room, the
           level's flags untouched; changed trap squares are redrawn. */
        lua_State *L = ext_runtime_lua();
        coordxy xstart = gx.xstart, ystart = gy.ystart,
                xsize = gx.xsize, ysize = gy.ysize;
        struct trap *t;
        int ntraps = 0, i, r;
        struct { coordxy x, y; int ttyp; } before[256];

        if (!L)
            return -1;
        for (t = gf.ftrap; t && ntraps < 256; t = t->ntrap, ntraps++)
            before[ntraps].x = t->tx, before[ntraps].y = t->ty,
            before[ntraps].ttyp = t->ttyp;
        create_des_coder(); /* (sets the origin to (1, 0)) */
        gx.xstart = 0, gy.ystart = 0, gx.xsize = COLNO, gy.ysize = ROWNO;
        r = run_des(L, code);
        free((genericptr_t) gc.coder);
        gc.coder = NULL;
        gx.xstart = xstart, gy.ystart = ystart;
        gx.xsize = xsize, gy.ysize = ysize;
        nhl_done(L);
        for (t = gf.ftrap; t; t = t->ntrap) {
            for (i = 0; i < ntraps; i++)
                if (before[i].x == t->tx && before[i].y == t->ty
                    && before[i].ttyp == t->ttyp)
                    break;
            if (i == ntraps)
                newsym(t->tx, t->ty);
        }
        if (r < 0)
            return -1;
    }
    json_reset();
    if (kind == 1 && ext_last_obj)
        put_object(ext_last_obj);
    else if (kind == 2 && ext_last_mon)
        put_monster(ext_last_mon);
    else
        json_emit("null");
    return 0;
}

static int
run_des(lua_State *L, const char *code)
{
    if (luaL_loadbuffer(L, code, strlen(code), "=extension") != LUA_OK) {
        impossible("extension des: %s", lua_tostring(L, -1));
        lua_pop(L, 1);
        return -1;
    }
    return nhl_pcall_handle(L, 0, 0, "extension", NHLpa_impossible) ? -1 : 0;
}

/* The object or monster a des.* callback is about. */
EMSCRIPTEN_KEEPALIVE int
ext_callback_subject(int kind)
{
    json_reset();
    if (kind == 1 && ext_last_obj)
        put_object(ext_last_obj);
    else if (kind == 2 && ext_last_mon)
        put_monster(ext_last_mon);
    else
        json_emit("null");
    return 0;
}

/* sp_lev coordinates during build are relative to the map origin */
static void
build_abscoord(coordxy *x, coordxy *y)
{
    if (build_L && gc.coder)
        cvt_to_abscoord(x, y);
}

/* level.floatState: dry support on water while the module's state holds
   this square for the current level */
boolean
ext_float_at(coordxy x, coordxy y)
{
    char *r;
    boolean yes;

    if (!replacement_branch.active || ext_level_index(&u.uz) < 0)
        return FALSE;
    r = js_ext_query("float", x, y);
    yes = (*r == 'y');
    free(r);
    return yes;
}

/* a slide in progress (api.map.permuteRectangles) paints landmarks */
static struct {
    boolean on;
    schar mark[COLNO][ROWNO]; /* 0: the square's own description rule,
                                 1: no landmark, 2: the one given */
    short sym[COLNO][ROWNO], color[COLNO][ROWNO];
} slide;

/* ---- 5. map descriptions ---------------------------------------------- */

struct map_description {
    struct map_description *next;
    d_level lev;
    coordxy x, y;
    short sym;          /* defsyms index + 1, or -(literal char), or 0 */
    short color;        /* CLR_*, or NO_COLOR for the background's own */
    char text[161];
};
static struct map_description *descs = 0;
int ext_ndescs = 0;

static struct map_description *
desc_at(coordxy x, coordxy y)
{
    struct map_description *d;

    for (d = descs; d; d = d->next)
        if (d->x == x && d->y == y && on_level(&d->lev, &u.uz))
            return d;
    return 0;
}

static int
set_desc(coordxy x, coordxy y, const char *text, int sym, int color)
{
    struct map_description *d = desc_at(x, y), **pp;

    if (!text) {
        if (!d)
            return 0;
        for (pp = &descs; *pp != d; pp = &(*pp)->next)
            ;
        *pp = d->next;
        free(d);
        ext_ndescs--;
        return 1;
    }
    if (!d) {
        d = (struct map_description *) alloc(sizeof *d);
        d->next = descs, descs = d;
        assign_level(&d->lev, &u.uz);
        d->x = x, d->y = y;
        ext_ndescs++;
    } else if (!strcmp(d->text, text) && d->sym == sym && d->color == color) {
        return 0;
    }
    Strcpy(d->text, text);
    d->sym = sym;
    d->color = color;
    return 1;
}

/* a map symbol by its defsyms name ("S_tree"), for map descriptions;
   symbols.c's loadsyms[] has the names */
extern const struct symparse loadsyms[];

EMSCRIPTEN_KEEPALIVE int
ext_defsym_index(const char *name)
{
    int i;

    for (i = 0; loadsyms[i].range; i++)
        if (loadsyms[i].range == SYM_PCHAR && !strcmp(loadsyms[i].name, name))
            return loadsyms[i].idx;
    return -1;
}

/* api.des.map_description: a second one on a square is an error */
EMSCRIPTEN_KEEPALIVE int
ext_op_des_description(int x, int y, const char *text, int sym, int color)
{
    coordxy cx = x, cy = y;

    build_abscoord(&cx, &cy);
    if (!isok(cx, cy) || desc_at(cx, cy))
        return -1;
    return set_desc(cx, cy, text, sym, color);
}

/* api.map.setDescription; text null clears */
EMSCRIPTEN_KEEPALIVE int
ext_op_set_description(int x, int y, const char *text, int sym, int color)
{
    int changed = set_desc(x, y, text, sym, color);

    if (changed)
        newsym(x, y);
    return changed;
}

/* sym: a map symbol + 1, minus a literal character, or 0 to keep the
   background's own symbol (a description that gives only a color) */
static void
set_symbol(glyph_info *gi, short sym, short color)
{
    if (sym > 0) {
        gi->gm.sym.symidx = sym - 1 + SYM_OFF_P;
        gi->ttychar = gs.showsyms[gi->gm.sym.symidx];
    } else if (sym < 0) {
        gi->ttychar = -sym;
    }
    if (color != NO_COLOR)
        gi->gm.sym.color = color;
}

/* A description changes how its square is drawn when it gives a symbol
   or a color (API.md "Drawing") */
static boolean
desc_drawn(struct map_description *d)
{
    return d && (d->sym || d->color != NO_COLOR);
}

/* map_glyphinfo(): a described square shows its symbol while the glyph
   there is the square's own background */
void
ext_desc_glyphinfo(coordxy x, coordxy y, int glyph, glyph_info *gi)
{
    struct map_description *d;
    int back;

    if (!isok(x, y))
        return;
    if (slide.on && slide.mark[x][y]) { /* a landmark carried by a slide */
        if (slide.mark[x][y] == 2)
            set_symbol(gi, slide.sym[x][y], slide.color[x][y]);
        return;
    }
    if (!ext_ndescs || !desc_drawn(d = desc_at(x, y)))
        return;
    back = back_to_glyph(x, y);
    if (glyph != back
        && !(glyph == cmap_to_glyph(S_darkroom)
             && back == cmap_to_glyph(S_room)))
        return;
    set_symbol(gi, d->sym, d->color);
}


/* farlook: the text in place of a map symbol's explanation */
const char *
ext_desc_text(coordxy x, coordxy y)
{
    struct map_description *d = ext_ndescs ? desc_at(x, y) : 0;

    return d ? d->text : 0;
}

/* ---- 6. module state (api.state) --------------------------------------- */

/* Each module's map as JSON text, in game memory. */
static char *mstate[EXT_MAX_MODULES];

EMSCRIPTEN_KEEPALIVE const char *
ext_state_get(int module)
{
    return mstate[module] ? mstate[module] : "{}";
}

EMSCRIPTEN_KEEPALIVE void
ext_state_put(int module, const char *json)
{
    free(mstate[module]);
    mstate[module] = dupstr(json);
}

/* ---- 7. views --------------------------------------------------------- */

/* an ObjectView; quantity < 0 is the object's own */
static void
put_object_n(struct obj *o, long quantity)
{
    struct ext_otype *t = ext_otype(o->otyp);
    char cls[2];

    cls[0] = def_oc_syms[(int) objects[o->otyp].oc_class].sym, cls[1] = 0;
    json_emit("{");
    json_key("oid", TRUE), json_int(o->o_id);
    field_str("id", OBJ_NAME(objects[o->otyp]));
    field_str("type", t ? t->id : OBJ_NAME(objects[o->otyp]));
    field_int("quantity", quantity < 0 ? o->quan : quantity);
    field_str("class", cls);
    field_str("material", materialnm[objects[o->otyp].oc_material]);
    field_str("called", has_oname(o) ? ONAME(o) : (char *) 0);
    field_int("eroded", o->oeroded);
    field_str("artifact", o->oartifact ? artifact_id(o->oartifact) : (char *) 0);
    field_bool("locked", o->olocked);
    field_bool("broken", o->obroken);
    json_emit("}");
}

static void
put_object(struct obj *o)
{
    put_object_n(o, -1L);
}

static const char *
mon_name(struct permonst *pm)
{
    return pm->pmnames[MALE] ? pm->pmnames[MALE] : pm->pmnames[NEUTRAL];
}

static void
put_monster(struct monst *m)
{
    struct ext_mtype *t = ext_mtype(monsndx(m->data));

    json_emit("{");
    json_key("mid", TRUE), json_int(m->m_id);
    field_str("name", mon_name(m->data));
    field_str("type", t ? t->id : mon_name(m->data));
    field_str("called", has_mgivenname(m) ? MGIVENNAME(m) : (char *) 0);
    field_int("x", m->mx);
    field_int("y", m->my);
    field_bool("peaceful", m->mpeaceful);
    field_bool("tame", m->mtame);
    json_emit("}");
}

static void
put_xy(const char *k, coordxy x, coordxy y, boolean first)
{
    json_key(k, first);
    json_emit("{");
    json_key("x", TRUE), json_int(x);
    field_int("y", y);
    json_emit("}");
}

/* "dungeon:<dnum>:<dlevel>" */
static void
put_place(const char *k, d_level *lev)
{
    char b[64];

    Sprintf(b, "dungeon:%d:%d", lev->dnum, lev->dlevel);
    field_str(k, b);
}

static boolean
carried_somewhere(struct obj *chain, unsigned oid)
{
    struct obj *o;

    for (o = chain; o; o = o->nobj)
        if (o->o_id == oid || (Has_contents(o) && carried_somewhere(o->cobj, oid)))
            return TRUE;
    return FALSE;
}

/* ---- 8. queries (synchronous; no time, no RNG) ------------------------- */

EMSCRIPTEN_KEEPALIVE int
ext_op_rn2(int n)
{
    return rn2(n);
}

EMSCRIPTEN_KEEPALIVE int
ext_op_display_rn2(int n)
{
    return rn2_on_display_rng(n);
}

/* the branch level id the hero is on, or "" */
EMSCRIPTEN_KEEPALIVE const char *
ext_op_level(void)
{
    const char *id = ext_level_id(&u.uz);

    return id ? id : "";
}

EMSCRIPTEN_KEEPALIVE long
ext_op_moves(void)
{
    return svm.moves;
}

/* api.hero(oid?); oid 0 leaves out `carries` */
EMSCRIPTEN_KEEPALIVE const char *
ext_op_hero(int oid)
{
    struct obj *o;
    const char *zone = 0, *lev = ext_level_id(&u.uz);
    boolean first = TRUE;

    if (In_endgame(&u.uz))
        zone = "endgame";
    else if (Is_sanctum(&u.uz))
        zone = "sanctum";
    else if (In_W_tower(u.ux, u.uy, &u.uz))
        zone = "wizard_tower";
    else if (In_sokoban(&u.uz) && !in_branch(&u.uz))
        zone = "sokoban";
    json_reset();
    json_emit("{");
    if (oid) {
        json_key("carries", TRUE), json_emit(carried_somewhere(gi.invent, oid)
                                    ? "true" : "false");
        first = FALSE;
    }
    json_key("x", first), json_int(u.ux);
    field_int("y", u.uy);
    field_bool("blind", Blind);
    field_bool("hallucinating", Hallucination);
    field_int("dex", ACURR(A_DEX));
    field_int("cha", ACURR(A_CHA));
    field_bool("female", flags.female);
    field_str("role", gu.urole.name.m);
    json_key("inventory", FALSE), json_emit("[");
    for (o = gi.invent; o; o = o->nobj) {
        if (o != gi.invent)
            json_emit(",");
        put_object(o);
        jlen--, jbuf[jlen] = 0; /* reopen the object for "lit" */
        field_bool("lit", o->lamplit);
        json_emit("}");
    }
    json_emit("]");
    field_bool("amulet", u.uhave.amulet);
    field_str("dungeon", svd.dungeons[u.uz.dnum].dname);
    field_str("level", lev);
    put_place("place", &u.uz);
    field_str("zone", zone);
    json_emit("}");
    return jbuf;
}

/* api.monsters(): every monster the hero can spot, fmon order */
EMSCRIPTEN_KEEPALIVE const char *
ext_op_monsters(void)
{
    struct monst *m;
    boolean any = FALSE;

    json_reset();
    json_emit("[");
    for (m = fmon; m; m = m->nmon) {
        if (DEADMONSTER(m) || !canspotmon(m))
            continue;
        if (any)
            json_emit(",");
        put_monster(m);
        any = TRUE;
    }
    json_emit("]");
    return jbuf;
}

/* api.objects_at(x, y): floor objects, oldest placed first: the level's
   object list (fobj, newest first) read backwards, not the square's pile,
   whose order boulders and burial change */
EMSCRIPTEN_KEEPALIVE const char *
ext_op_objects_at(int x, int y)
{
    struct obj *o, *pile[512];
    int n = 0;

    json_reset();
    json_emit("[");
    if (isok(x, y))
        for (o = fobj; o && n < 512; o = o->nobj)
            if (o->ox == x && o->oy == y)
                pile[n++] = o;
    while (n-- > 0) {
        put_object(pile[n]);
        if (n)
            json_emit(",");
    }
    json_emit("]");
    return jbuf;
}

EMSCRIPTEN_KEEPALIVE const char *
ext_op_monster_at(int x, int y)
{
    struct monst *m = isok(x, y) ? m_at(x, y) : 0;

    json_reset();
    if (m && !DEADMONSTER(m))
        put_monster(m);
    else
        json_emit("null");
    return jbuf;
}

/* api.map.getmap(x, y): nhl_getmap()'s record (nhlua.c) plus stairs' up */
EMSCRIPTEN_KEEPALIVE const char *
ext_op_getmap(int x, int y)
{
    struct rm *lev = &levl[x][y];
    char ch[2];
    stairway *sway;

    ch[0] = ext_typ2chr(lev->typ), ch[1] = 0;
    json_reset();
    json_emit("{");
    json_key("glyph", TRUE), json_int(lev->glyph);
    field_int("typ", lev->typ);
    field_str("typ_name", levltyp_to_name(lev->typ));
    field_str("mapchr", ch);
    field_int("seenv", lev->seenv);
    field_bool("horizontal", lev->horizontal);
    field_bool("lit", lev->lit);
    field_bool("waslit", lev->waslit);
    field_int("roomno", lev->roomno);
    field_bool("edge", lev->edge);
    field_bool("candig", lev->candig);
    field_bool("has_trap", t_at(x, y) != 0);
    json_key("flags", FALSE), json_emit("{");
    if (IS_DOOR(lev->typ)) {
        json_key("nodoor", TRUE), json_emit(lev->flags == D_NODOOR ? "true" : "false");
        field_bool("broken", lev->flags & D_BROKEN);
        field_bool("isopen", lev->flags & D_ISOPEN);
        field_bool("closed", lev->flags & D_CLOSED);
        field_bool("locked", lev->flags & D_LOCKED);
        field_bool("trapped", lev->flags & D_TRAPPED);
    } else if (IS_ALTAR(lev->typ)) {
        json_key("shrine", TRUE), json_emit((lev->flags & AM_SHRINE) ? "true" : "false");
    } else if (IS_THRONE(lev->typ)) {
        json_key("looted", TRUE), json_emit((lev->flags & T_LOOTED) ? "true" : "false");
    } else if (lev->typ == TREE) {
        json_key("looted", TRUE), json_emit((lev->flags & TREE_LOOTED) ? "true" : "false");
        field_bool("swarm", lev->flags & TREE_SWARM);
    } else if (IS_FOUNTAIN(lev->typ)) {
        json_key("looted", TRUE), json_emit((lev->flags & F_LOOTED) ? "true" : "false");
        field_bool("warned", lev->flags & F_WARNED);
    } else if (IS_SINK(lev->typ)) {
        json_key("pudding", TRUE), json_emit((lev->flags & S_LPUDDING) ? "true" : "false");
        field_bool("dishwasher", lev->flags & S_LDWASHER);
        field_bool("ring", lev->flags & S_LRING);
    } else if ((lev->typ == STAIRS || lev->typ == LADDER)
               && (sway = stairway_at(x, y)) != 0) {
        json_key("up", TRUE), json_emit(sway->up ? "true" : "false");
    }
    json_emit("}}");
    return jbuf;
}

EMSCRIPTEN_KEEPALIVE int
ext_op_is_lit(int x, int y)
{
    return levl[x][y].lit || templit(x, y);
}

EMSCRIPTEN_KEEPALIVE int
ext_op_can_see(int x, int y)
{
    if (gv.vision_full_recalc)
        vision_recalc(0);
    return !Blind && cansee(x, y);
}

/* ---- 9. hooks --------------------------------------------------------- */

/* The events some listener waits for (js/extensions.js sets them). */
static const char *const event_names[] = {
    "cmd_before", "hero_step", "monster_lifesave", "hero_bump", "hero_kick",
    "hero_climb", "door_message", "attack_monster", "hero_attack_monster",
    "object_used", "pick_lock", "pickup", "monster_action",
    "monster_attack_hero", "monster_killed", "chat", "level_leave",
    "level_travel", "end_turn", 0
};
static unsigned long listening = 0;

EMSCRIPTEN_KEEPALIVE int
ext_listen(const char *event)
{
    int i;

    for (i = 0; event_names[i]; i++)
        if (!strcmp(event_names[i], event)) {
            listening |= 1UL << i;
            return 1;
        }
    return 0;
}

static boolean
heard(const char *event)
{
    int i;

    if (!listening)
        return FALSE;
    for (i = 0; event_names[i]; i++)
        if (!strcmp(event_names[i], event))
            return (listening & (1UL << i)) != 0;
    return FALSE;
}

/* the payload is the JSON just built */
static int
dispatch(const char *event)
{
    char *payload = dupstr(jbuf);
    int r = js_ext_event(event, payload);

    free(payload);
    return r;
}

static void
put_level_name(void)
{
    field_str("level", ext_level_id(&u.uz));
}

int
ext_hook_cmd_before(const char *command)
{
    if (!heard("cmd_before"))
        return EXT_PASS;
    json_reset();
    json_string(command);
    return dispatch("cmd_before");
}

/* hero_step, hero_bump, hero_kick: { from, to, level } */
int
ext_hook_move(const char *event, coordxy tx, coordxy ty)
{
    if (!heard(event))
        return EXT_PASS;
    json_reset();
    json_emit("{");
    put_xy("from", u.ux, u.uy, TRUE);
    put_xy("to", tx, ty, FALSE);
    put_level_name();
    json_emit("}");
    return dispatch(event);
}

int
ext_hook_hero_climb(void)
{
    if (!heard("hero_climb"))
        return EXT_PASS;
    json_reset();
    json_emit("{");
    put_xy("at", u.ux, u.uy, TRUE);
    put_level_name();
    json_emit("}");
    return dispatch("hero_climb");
}

void
ext_hook_level_leave(void)
{
    if (!heard("level_leave"))
        return;
    json_reset();
    json_emit("null");
    (void) dispatch("level_leave");
}

void
ext_hook_level_travel(d_level *from, boolean new_level)
{
    if (!heard("level_travel"))
        return;
    json_reset();
    json_emit("{\"from\":{");
    json_key("dnum", TRUE), json_int(from->dnum);
    field_int("dlevel", from->dlevel);
    json_emit("},\"to\":{");
    json_key("dnum", TRUE), json_int(u.uz.dnum);
    field_int("dlevel", u.uz.dlevel);
    field_int("x", u.ux);
    field_int("y", u.uy);
    json_emit("}");
    field_bool("new_level", new_level);
    json_emit("}");
    (void) dispatch("level_travel");
}

void
ext_hook_end_turn(void)
{
    if (!heard("end_turn"))
        return;
    json_reset();
    json_emit("{");
    json_key("timeSpent", TRUE), json_emit(svc.context.move ? "true" : "false");
    json_emit("}");
    (void) dispatch("end_turn");
    flush_screen(1);
}

/* ---- 10. operations that may print or ask ------------------------------ */

EMSCRIPTEN_KEEPALIVE void
ext_op_pline(const char *text)
{
    pline("%s", text);
}

EMSCRIPTEN_KEEPALIVE int
ext_op_yn(const char *question)
{
    return yn_function(question, ynchars, 'n', FALSE);
}

/* api.passage: lines already broken by js/extensions.js, '\n' between */
EMSCRIPTEN_KEEPALIVE void
ext_op_passage(const char *text)
{
    winid win = create_nhwindow(NHW_MENU);
    char *buf = dupstr(text), *line = buf, *nl;

    for (;;) {
        nl = strchr(line, '\n');
        if (nl)
            *nl = 0;
        putstr(win, 0, line);
        if (!nl)
            break;
        line = nl + 1;
    }
    free(buf);
    display_nhwindow(win, FALSE);
    destroy_nhwindow(win);
}

/* ---- 11. monsters by id --------------------------------------------- */

/* a live monster on this level by m_id */
static struct monst *
monster_by_id(unsigned mid)
{
    struct monst *m;

    for (m = fmon; m; m = m->nmon)
        if (!DEADMONSTER(m) && m->m_id == mid)
            return m;
    return 0;
}

/* ... and one of the module types */
static struct monst *
module_monster(unsigned mid)
{
    struct monst *m = monster_by_id(mid);

    return (m && ext_mtype(monsndx(m->data))) ? m : 0;
}

/* api.monster.current(mid): the view plus hit points */
EMSCRIPTEN_KEEPALIVE const char *
ext_op_monster_current(int mid)
{
    struct monst *m = module_monster(mid);

    json_reset();
    if (!m) {
        json_emit("null");
        return jbuf;
    }
    put_monster(m);
    jlen--, jbuf[jlen] = 0;
    field_int("hp", m->mhp);
    field_int("max_hp", m->mhpmax);
    json_emit("}");
    return jbuf;
}

/* ---- 12. api.map.permuteRectangles ----------------------------------- */

/* Rectangles of equal size trade places: rectangle i goes to where
   rectangle order[i] - 1 was.  Everything on them moves with them; the
   slide is drawn first (API.md, "Drawing the frames"). */

struct cell_img {
    int glyph;           /* the glyph displayed there */
    schar mark;          /* 1: the landmark below is drawn over it */
    short sym, color;
};

static boolean
open_ground(int glyph)
{
    int c;

    if (!glyph_is_cmap(glyph))
        return FALSE;
    c = glyph_to_cmap(glyph);
    return c == S_stone || c == S_room || c == S_darkroom || c == S_corr
           || c == S_litcorr;
}

/* paint one cell of an image (or nothing's landmark) at (x, y) */
static void
paint(coordxy x, coordxy y, const struct cell_img *c)
{
    if (!isok(x, y))
        return;
    slide.mark[x][y] = c->mark ? 2 : 1;
    slide.sym[x][y] = c->sym;
    slide.color[x][y] = c->color;
    show_glyph(x, y, c->glyph);
}

/* a square back as the map remembers it */
static void
paint_remembered(coordxy x, coordxy y)
{
    if (!isok(x, y))
        return;
    slide.mark[x][y] = 0;
    show_glyph(x, y, levl[x][y].glyph);
}

/* where an image is drawn after frame k of nframes */
static int
slide_offset(int d, int k, int nframes, int step, int nweights,
             const int *weights)
{
    long p = 0, t = 0;
    int i, a = d < 0 ? -d : d;

    if (nweights) {
        for (i = 0; i < nweights; i++) {
            t += weights[i];
            if (i < k)
                p += weights[i];
        }
        a = (int) ((a * p * 2 + t) / (2 * t));
    } else {
        a = min(a, k * step);
    }
    return d < 0 ? -a : a;
}

static boolean
rect_has(const int *r, coordxy x, coordxy y)
{
    return x >= r[0] && x < r[0] + r[2] && y >= r[1] && y < r[1] + r[3];
}

/* a structure that a moving rectangle would cut in two */
static boolean
cut_by(const int *r, int lx, int ly, int hx, int hy)
{
    boolean meets = hx >= r[0] && lx < r[0] + r[2] && hy >= r[1]
                    && ly < r[1] + r[3];
    boolean inside = lx >= r[0] && hx < r[0] + r[2] && ly >= r[1]
                     && hy < r[1] + r[3];

    return meets && !inside;
}

#define PERMUTE_OK 0
#define SPLIT_ROOM 1
#define SPLIT_ARRIVAL 2
#define SPLIT_WORM 3
#define SPLIT_TRAP 4
#define SPLIT_PIT 5
#define SPLIT_DRAWBRIDGE 6

static int
permute_refusal(int n, const int *r, const int *order)
{
    int i, k;
    struct monst *m;
    struct trap *t;

    for (i = 0; i < n; i++) {
        const int *ri = &r[4 * i];

        if (order[i] - 1 == i)
            continue;
        for (k = 0; k < svn.nroom; k++)
            if (cut_by(ri, svr.rooms[k].lx - 1, svr.rooms[k].ly - 1,
                       svr.rooms[k].hx + 1, svr.rooms[k].hy + 1))
                return SPLIT_ROOM;
        if (cut_by(ri, svu.updest.lx, svu.updest.ly, svu.updest.hx,
                   svu.updest.hy)
            || cut_by(ri, svd.dndest.lx, svd.dndest.ly, svd.dndest.hx,
                      svd.dndest.hy))
            return SPLIT_ARRIVAL;
        for (m = fmon; m; m = m->nmon)
            if (!DEADMONSTER(m) && m->wormno && rect_has(ri, m->mx, m->my))
                return SPLIT_WORM;
        for (t = gf.ftrap; t; t = t->ntrap) {
            if (rect_has(ri, t->tx, t->ty)
                && ((t->launch.x && !rect_has(ri, t->launch.x, t->launch.y))
                    || (t->teledest.x
                        && !rect_has(ri, t->teledest.x, t->teledest.y))))
                return SPLIT_TRAP;
        }
        if (u.utrap && u.utraptype == TT_PIT && rect_has(ri, u.ux, u.uy)
            && !rect_has(ri, u.ux0, u.uy0))
            ; /* the pit goes with the hero */
        for (coordxy x = ri[0]; x < ri[0] + ri[2]; x++)
            for (coordxy y = ri[1]; y < ri[1] + ri[3]; y++)
                if (isok(x, y) && (IS_DRAWBRIDGE(levl[x][y].typ)
                                   || is_drawbridge_wall(x, y) >= 0))
                    return SPLIT_DRAWBRIDGE;
    }
    return PERMUTE_OK;
}

/* Where square (x, y) goes: into the destination of the moving rectangle
   that holds it, or nowhere. */
static int perm_n;
static const int *perm_r, *perm_order;

static boolean
moved_to(coordxy x, coordxy y, coordxy *nx, coordxy *ny)
{
    int i;

    for (i = 0; i < perm_n; i++) {
        const int *ri = &perm_r[4 * i], *rd = &perm_r[4 * (perm_order[i] - 1)];

        if (perm_order[i] - 1 != i && rect_has(ri, x, y)) {
            *nx = x + rd[0] - ri[0], *ny = y + rd[1] - ri[1];
            return TRUE;
        }
    }
    *nx = x, *ny = y;
    return FALSE;
}

#define MOVE_XY(X, Y) do { coordxy nx_, ny_;                          \
        if (moved_to((X), (Y), &nx_, &ny_)) (X) = nx_, (Y) = ny_; } while (0)

/* a rectangle (room, zone) moves when one moving rectangle holds it */
static void
move_box(coordxy *lx, coordxy *ly, coordxy *hx, coordxy *hy)
{
    coordxy nx, ny, mx, my;

    if (moved_to(*lx, *ly, &nx, &ny) && moved_to(*hx, *hy, &mx, &my)
        && mx - nx == *hx - *lx && my - ny == *hy - *ly)
        *lx = nx, *ly = ny, *hx = mx, *hy = my;
}

static void
commit_permutation(int n, const int *r, const int *order)
{
    int k, cells = COLNO * ROWNO;
    struct {
        coordxy x, y;
        struct rm loc;
        struct obj *pile;
        struct monst *mon;
    } *sq;
    int nsq = 0;
    coordxy x, y, nx, ny;
    struct obj *o, *next;
    struct trap *t;
    struct engr *e;
    stairway *st;
    struct exclusion_zone *z;
    struct map_description *d;

    perm_n = n, perm_r = r, perm_order = order;
    sq = (void *) alloc(cells * sizeof *sq);
    /* take every moving square up ... */
    for (x = 1; x < COLNO; x++)
        for (y = 0; y < ROWNO; y++) {
            if (!moved_to(x, y, &nx, &ny))
                continue;
            sq[nsq].x = x, sq[nsq].y = y;
            sq[nsq].loc = levl[x][y];
            sq[nsq].pile = 0;
            for (o = svl.level.objects[x][y]; o; o = next) {
                next = o->nexthere;
                remove_object(o);
                o->nexthere = sq[nsq].pile; /* bottom of the pile first */
                sq[nsq].pile = o;
            }
            if ((sq[nsq].mon = m_at(x, y)) != 0)
                remove_monster(x, y);
            nsq++;
        }
    /* ... and set it down where it goes */
    for (k = 0; k < nsq; k++) {
        (void) moved_to(sq[k].x, sq[k].y, &nx, &ny);
        levl[nx][ny] = sq[k].loc;
        for (o = sq[k].pile; o; o = next) {
            next = o->nexthere;
            place_object(o, nx, ny);
        }
        if (sq[k].mon)
            place_monster(sq[k].mon, nx, ny);
    }
    free(sq);
    /* everything else that holds a position */
    if (moved_to(u.ux, u.uy, &nx, &ny)) {
        u.ux = nx, u.uy = ny;
        u.ux0 = u.ux, u.uy0 = u.uy;
    }
    for (t = gf.ftrap; t; t = t->ntrap) {
        MOVE_XY(t->tx, t->ty);
        if (t->launch.x)
            MOVE_XY(t->launch.x, t->launch.y);
        if (t->teledest.x)
            MOVE_XY(t->teledest.x, t->teledest.y);
    }
    for (e = head_engr; e; e = e->nxt_engr)
        MOVE_XY(e->engr_x, e->engr_y);
    for (st = gs.stairs; st; st = st->next)
        MOVE_XY(st->sx, st->sy);
    for (k = 0; k < gd.doorindex; k++)
        MOVE_XY(svd.doors[k].x, svd.doors[k].y);
    for (d = descs; d; d = d->next)
        if (on_level(&d->lev, &u.uz))
            MOVE_XY(d->x, d->y);
    for (k = 0; k < svn.nroom; k++)
        move_box(&svr.rooms[k].lx, &svr.rooms[k].ly, &svr.rooms[k].hx,
                 &svr.rooms[k].hy);
    for (z = sve.exclusion_zones; z; z = z->next)
        move_box(&z->lx, &z->ly, &z->hx, &z->hy);
}

static void
capture_cell(coordxy x, coordxy y, struct cell_img *c)
{
    struct map_description *d = ext_ndescs ? desc_at(x, y) : 0;
    int back = back_to_glyph(x, y);

    c->glyph = glyph_at(x, y);
    c->mark = desc_drawn(d)
              && (c->glyph == back
                  || (c->glyph == cmap_to_glyph(S_darkroom)
                      && back == cmap_to_glyph(S_room)));
    c->sym = c->mark ? d->sym : 0;
    c->color = c->mark ? d->color : NO_COLOR;
}

EMSCRIPTEN_KEEPALIVE int
ext_op_permute(int n, const int *r, const int *order, int step, int nweights,
               const int *weights)
{
    int w = r[2], h = r[3], i, j, k, pass, nframes = 0, reason, hero = -1;
    struct cell_img *img;
    schar *kind;          /* per rectangle: 0 none, 1 static, 2 sliding */
    int *px, *py;         /* where each sliding image was last drawn */
    static const struct cell_img stone = { 0, 0, 0, NO_COLOR };
    struct cell_img blank = stone;

    if ((reason = permute_refusal(n, r, order)) != PERMUTE_OK)
        return reason;
    img = (struct cell_img *) alloc(n * w * h * sizeof *img);
    kind = (schar *) alloc(n);
    px = (int *) alloc(n * sizeof *px);
    py = (int *) alloc(n * sizeof *py);
    blank.glyph = cmap_to_glyph(S_stone);
    for (i = 0; i < n; i++) {
        const int *ri = &r[4 * i];
        boolean terrain = FALSE, ground = TRUE, has_hero = FALSE;
        coordxy dx, dy;

        kind[i] = 0;
        px[i] = ri[0], py[i] = ri[1];
        if (order[i] - 1 == i)
            continue;
        for (dx = 0; dx < w; dx++)
            for (dy = 0; dy < h; dy++) {
                coordxy x = ri[0] + dx, y = ri[1] + dy;
                struct cell_img *c = &img[(i * w + dx) * h + dy];

                capture_cell(x, y, c);
                if (levl[x][y].typ != STONE)
                    terrain = TRUE;
                if (!open_ground(c->glyph))
                    ground = FALSE;
                if (u.ux == x && u.uy == y)
                    has_hero = TRUE;
            }
        if (!terrain)
            continue;
        kind[i] = (ground && !has_hero) ? 1 : 2;
        if (has_hero)
            hero = i;
        if (nweights) {
            nframes = nweights;
        } else {
            const int *rd = &r[4 * (order[i] - 1)];
            int far = max(abs(rd[0] - ri[0]), abs(rd[1] - ri[1]));

            nframes = max(nframes, (far + step - 1) / step);
        }
    }
    for (i = 0; i < n && !kind[i]; i++)
        ;
    if (i < n) {
        display_nhwindow(WIN_MESSAGE, FALSE);
        (void) memset(&slide, 0, sizeof slide);
        slide.on = TRUE;
        for (k = 1; k <= nframes; k++) {
            /* 1: clear the sliding images where they were drawn */
            for (i = 0; i < n; i++) {
                coordxy dx, dy;

                if (kind[i] != 2)
                    continue;
                for (dx = 0; dx < w; dx++)
                    for (dy = 0; dy < h; dy++) {
                        coordxy x = px[i] + dx, y = py[i] + dy;
                        const struct cell_img *land = 0;
                        boolean footprint = FALSE;

                        for (j = 0; j < n; j++) {
                            const int *rj = &r[4 * j];

                            if (kind[j] && rect_has(rj, x, y))
                                footprint = TRUE;
                        }
                        if (!footprint) {
                            paint_remembered(x, y);
                            continue;
                        }
                        /* the image that lands on (x, y) */
                        for (j = 0; j < n; j++) {
                            const int *rd = &r[4 * (order[j] - 1)];

                            if (kind[j] && order[j] - 1 != j && rect_has(rd, x, y))
                                land = &img[(j * w + x - rd[0]) * h + y - rd[1]];
                        }
                        paint(x, y, land && open_ground(land->glyph) ? land
                                                                     : &blank);
                    }
            }
            /* 2: open ground that slides, at both ends */
            for (i = 0; i < n; i++) {
                const int *ri = &r[4 * i], *rd = &r[4 * (order[i] - 1)];
                coordxy dx, dy;

                if (kind[i] != 1)
                    continue;
                for (dx = 0; dx < w; dx++)
                    for (dy = 0; dy < h; dy++) {
                        const struct cell_img *c = &img[(i * w + dx) * h + dy];

                        paint(ri[0] + dx, ri[1] + dy, c);
                        paint(rd[0] + dx, rd[1] + dy, c);
                    }
            }
            /* 3: the rest at this frame's place: open ground, then the
               other cells; the hero's image last in each pass */
            for (i = 0; i < n; i++) {
                const int *ri = &r[4 * i], *rd = &r[4 * (order[i] - 1)];

                if (kind[i] != 2)
                    continue;
                px[i] = ri[0] + slide_offset(rd[0] - ri[0], k, nframes, step,
                                             nweights, weights);
                py[i] = ri[1] + slide_offset(rd[1] - ri[1], k, nframes, step,
                                             nweights, weights);
            }
            for (pass = 0; pass < 2; pass++)
                for (j = 0; j <= n; j++) {
                    coordxy dx, dy;

                    i = (j < n) ? j : hero;
                    if (i < 0 || kind[i] != 2 || (j < n && i == hero))
                        continue;
                    for (dx = 0; dx < w; dx++)
                        for (dy = 0; dy < h; dy++) {
                            const struct cell_img *c = &img[(i * w + dx) * h + dy];

                            if (open_ground(c->glyph) == (pass == 0))
                                paint(px[i] + dx, py[i] + dy, c);
                        }
                }
            flush_screen(1);
            nh_delay_output();
        }
        slide.on = FALSE;
    }
    free(img), free(kind), free(px), free(py);
    vision_recalc(2);
    commit_permutation(n, r, order);
    fix_wall_spines(1, 0, COLNO - 1, ROWNO - 1);
    set_wall_state();
    vision_reset();
    docrt();
    return PERMUTE_OK;
}

/* ---- 13. reflections (api.map.reflect) --------------------------------- */

#define EXT_MAX_REFLECTIONS 16
static struct reflection {
    coordxy sx, sy, tx, ty;
    int shown;          /* the glyph it last painted, or NO_GLYPH */
} reflections[EXT_MAX_REFLECTIONS];
static int nreflections = 0;

/* what the overlay at (tx, ty) shows, or NO_GLYPH */
static int
reflected_glyph(struct reflection *rf)
{
    struct monst *m;
    struct obj *o;

    if (u.ux == rf->sx && u.uy == rf->sy) /* hallucinated too (API.md) */
        return Hallucination
                   ? monnum_to_glyph(random_monster(rn2_on_display_rng), Ugender)
                   : hero_glyph;
    if ((m = m_at(rf->sx, rf->sy)) != 0)
        return mon_to_glyph(m, rn2_on_display_rng);
    if ((o = svl.level.objects[rf->sx][rf->sy]) != 0)
        return obj_to_glyph(o, rn2_on_display_rng);
    return NO_GLYPH;
}

static void
show_reflection(struct reflection *rf)
{
    int g = reflected_glyph(rf);

    if (g != NO_GLYPH) {
        show_glyph(rf->tx, rf->ty, g);
        rf->shown = g;
    } else if (rf->shown != NO_GLYPH && !slide.on) {
        /* the source emptied: the target shows what it would without the
           overlay (API.md reflect) */
        rf->shown = NO_GLYPH;
        newsym(rf->tx, rf->ty);
    }
}

/* flush_screen(): overlays are recomputed on every flush */
void
ext_refresh_reflections(void)
{
    int i;

    for (i = 0; i < nreflections; i++)
        show_reflection(&reflections[i]);
}

/* Livesnap restore (livesnap-import.c): the active level's overlays come
   back from the module state that lists them (API.md level.reflectionState),
   without module code; the first redraw paints them. */
void
ext_restore_reflections(void)
{
    char *s = js_ext_query("reflections", 0, 0), *p = s;
    int sx, sy, tx, ty, n;

    nreflections = 0;
    while (p && (p = strchr(p, '[')) != 0) {
        if (sscanf(p, "[%d,%d,%d,%d]%n", &sx, &sy, &tx, &ty, &n) == 4
            && nreflections < EXT_MAX_REFLECTIONS) {
            reflections[nreflections].sx = sx, reflections[nreflections].sy = sy;
            reflections[nreflections].tx = tx, reflections[nreflections].ty = ty;
            reflections[nreflections].shown = NO_GLYPH;
            nreflections++;
            p += n;
        } else {
            p++;
        }
    }
    free(s);
}

/* goto_level(), after level_leave: the overlays are transient */
void
ext_clear_reflections(void)
{
    nreflections = 0;
}

EMSCRIPTEN_KEEPALIVE int
ext_op_reflect(int sx, int sy, int tx, int ty)
{
    int i;

    for (i = 0; i < nreflections; i++)
        if (reflections[i].tx == tx && reflections[i].ty == ty)
            break;
    if (i == nreflections) {
        if (nreflections >= EXT_MAX_REFLECTIONS)
            return 0;
        nreflections++;
    }
    reflections[i].sx = sx, reflections[i].sy = sy;
    reflections[i].tx = tx, reflections[i].ty = ty;
    reflections[i].shown = NO_GLYPH;
    if (reflected_glyph(&reflections[i]) == NO_GLYPH) {
        newsym(tx, ty);
        return 0;
    }
    show_reflection(&reflections[i]);
    return 1;
}

EMSCRIPTEN_KEEPALIVE int
ext_op_unreflect(int tx, int ty)
{
    int i;

    for (i = 0; i < nreflections; i++)
        if (reflections[i].tx == tx && reflections[i].ty == ty) {
            reflections[i] = reflections[--nreflections];
            break;
        }
    newsym(tx, ty);
    return 1;
}

/* ---- 14. objects by id ------------------------------------------------- */

static struct obj *
find_in(struct obj *chain, unsigned oid)
{
    struct obj *o, *found;

    for (o = chain; o; o = o->nobj) {
        if (o->o_id == oid)
            return o;
        if (Has_contents(o) && (found = find_in(o->cobj, oid)) != 0)
            return found;
    }
    return 0;
}

/* Where an object is, for the operations that reach it:
   1 hero's pack, 2 floor here, 3 buried here, 4 a monster's pack here
   (each at any depth inside containers). */
static struct obj *
find_object(unsigned oid, int *where, struct monst **owner)
{
    struct obj *o;
    struct monst *m;

    if ((o = find_in(gi.invent, oid)) != 0)
        return *where = 1, o;
    if ((o = find_in(fobj, oid)) != 0)
        return *where = 2, o;
    if ((o = find_in(svl.level.buriedobjlist, oid)) != 0)
        return *where = 3, o;
    for (m = fmon; m; m = m->nmon)
        if (!DEADMONSTER(m) && (o = find_in(m->minvent, oid)) != 0) {
            if (owner)
                *owner = m;
            return *where = 4, o;
        }
    return *where = 0, (struct obj *) 0;
}

/* After something left container `box`: the containers around it weigh
   what they now hold.  Returns the outermost one. */
static struct obj *
reweigh_from(struct obj *box)
{
    for (;;) {
        box->owt = weight(box);
        if (box->where != OBJ_CONTAINED)
            return box;
        box = box->ocontainer;
    }
}

/* the outermost object holding o (o itself when not contained) */
static struct obj *
outermost(struct obj *o)
{
    while (o->where == OBJ_CONTAINED)
        o = o->ocontainer;
    return o;
}

static int
objtype_by_name(const char *id)
{
    int otyp = ext_object_by_id(id);

    return otyp >= 0 ? otyp : ext_find_native_object(id);
}

/* buc: 1 blessed, -1 cursed, 0 uncursed, other: as made */
static void
set_buc(struct obj *o, int buc)
{
    if (buc == 1)
        bless(o);
    else if (buc == -1)
        curse(o);
    else if (buc == 0)
        uncurse(o);
}

/* ---- 15. operations on objects --------------------------------------- */

static int
artifact_by_id(const char *id)
{
    int i;

    for (i = 0; i < ext_narts; i++)
        if (!strcmp(ext_atypes[i].id, id))
            return i;
    return -1;
}


/* api.createObject; spe/quantity -1 and buc 2 leave them as made */
EMSCRIPTEN_KEEPALIVE int
ext_op_create_object(const char *id, const char *artifact, int quantity,
                     int spe, int buc, int x, int y, int at)
{
    int otyp = objtype_by_name(id), a = *artifact ? artifact_by_id(artifact) : -1;
    struct obj *o;

    json_reset();
    if (otyp < 0 || (*artifact && a < 0))
        return -1;
    o = mksobj(otyp, FALSE, FALSE);
    if (quantity > 0)
        o->quan = quantity;
    if (spe != -1000)
        o->spe = spe;
    set_buc(o, buc);
    if (a >= 0) {
        int artinum = ext_atypes[a].artinum;

        if (exist_artifact(otyp, artiname(artinum))
            && !ext_artifact_kept(artinum)) {
            obfree(o, (struct obj *) 0);
            json_emit("null");
            return 0;
        }
        o = oname(o, artiname(artinum), ONAME_LEVEL_DEF | ONAME_KNOW_ARTI);
        o->dknown = o->known = o->rknown = 1;
        discover_artifact(artinum);
        if (ext_atypes[a].identified) {
            boolean b = o->bknown;

            fully_identify_obj(o);
            o->bknown = b;
        }
    }
    o->owt = weight(o);
    if (at) {
        place_object(o, x, y);
        newsym(x, y);
    } else {
        o = hold_another_object(o, "Oops!  %s out of your grasp!",
                                The(aobjnam(o, "slip")), (const char *) 0);
    }
    if (o)
        put_object(o);
    else
        json_emit("null");
    return 0;
}

/* api.setLock: lock 0 locked, 1 unlocked, 2 broken; known -1 unchanged */
EMSCRIPTEN_KEEPALIVE int
ext_op_set_lock(int oid, int lock, int known)
{
    int where;
    struct obj *o = find_object(oid, &where, 0), *top;
    struct ext_otype *t = o ? ext_otype(o->otyp) : 0;

    if (!o || !t || !Is_box(o))
        return 0;
    o->olocked = (lock == 0);
    o->obroken = (lock == 2);
    if (known >= 0)
        o->lknown = known;
    top = outermost(o);
    if (top->where == OBJ_INVENT)
        update_inventory();
    else if (top->where == OBJ_FLOOR)
        newsym(top->ox, top->oy);
    return 1;
}

/* api.markPrize: the branch's prize, as des.object's achievement */
EMSCRIPTEN_KEEPALIVE int
ext_op_mark_prize(int oid)
{
    int where, i;
    struct obj *o = find_object(oid, &where, 0);

    if (!o || !replacement_branch.active || svc.context.achieveo.soko_prize_oid)
        return 0;
    for (i = 0; u.uachieved[i]; i++)
        if (u.uachieved[i] == ACH_SOKO_PRIZE)
            return 0;
    svc.context.achieveo.soko_prize_oid = o->o_id;
    svc.context.achieveo.soko_prize_otyp = o->otyp;
    o->nomerge = 1;
    return 1;
}


/* api.consume: one of the object, wherever the hero can reach it */
EMSCRIPTEN_KEEPALIVE int
ext_op_consume(int oid)
{
    int where;
    struct obj *o = find_object(oid, &where, 0), *box, *one;

    if (!o || (where != 1 && where != 2))
        return 0;
    if (o->where == OBJ_INVENT && (o->owornmask & ~(W_WEP | W_SWAPWEP
                                                   | W_QUIVER)))
        return 0; /* worn */
    if (o->oartifact && artifact_id(o->oartifact))
        ext_artifact_keep(o->oartifact);
    if (o->where == OBJ_INVENT) {
        useup(o);
    } else if (o->where == OBJ_FLOOR) {
        useupf(o, 1L);
    } else { /* inside a container, at any depth */
        box = o->ocontainer;
        one = (o->quan > 1L) ? splitobj(o, 1L) : o;
        obj_extract_self(one);
        obfree(one, (struct obj *) 0);
        if (reweigh_from(box)->where == OBJ_INVENT)
            update_inventory();
    }
    return 1;
}

/* api.moveObject: a floor stack to open ground */
EMSCRIPTEN_KEEPALIVE int
ext_op_move_object(int oid, int x, int y)
{
    struct obj *o;
    coordxy ox, oy;

    for (o = fobj; o; o = o->nobj)
        if (o->o_id == (unsigned) oid)
            break;
    if (!o || o->otyp == BOULDER || o == uball || o == uchain
        || !isok(x, y) || !ACCESSIBLE(levl[x][y].typ))
        return 0;
    ox = o->ox, oy = o->oy;
    obj_extract_self(o);
    place_object(o, x, y);
    newsym(ox, oy);
    newsym(x, y);
    return 1;
}

static boolean
level_place(const char *id, d_level *lev)
{
    int i = level_by_id(id), dnum, dlevel;

    if (i >= 0) {
        lev->dnum = sokoban_dnum;
        lev->dlevel = replacement_branch.nlevels - i;
        return TRUE;
    }
    if (sscanf(id, "dungeon:%d:%d", &dnum, &dlevel) == 2 && dnum >= 0
        && dnum < svn.n_dgns && dlevel >= 1
        && dlevel <= svd.dungeons[dnum].num_dunlevs) {
        lev->dnum = dnum, lev->dlevel = dlevel;
        return TRUE;
    }
    return FALSE;
}

/* api.sendObject: as a trap door ships it (MIGR_RANDOM | MIGR_NOBREAK) */
EMSCRIPTEN_KEEPALIVE int
ext_op_send_object(int oid, const char *levelid)
{
    int where;
    struct obj *o = find_object(oid, &where, 0), *top, *box;
    d_level lev;

    if (!level_place(levelid, &lev) || level_by_id(levelid) < 0)
        return -1;
    if (on_level(&lev, &u.uz) || !o || where != 2)
        return 0;
    top = outermost(o);
    box = (o->where == OBJ_CONTAINED) ? o->ocontainer : 0;
    obj_extract_self(o);
    if (box)
        (void) reweigh_from(box);
    newsym(top->ox, top->oy);
    add_to_migration(o);
    o->ox = lev.dnum;
    o->oy = lev.dlevel;
    o->owornmask = (long) (MIGR_RANDOM | MIGR_NOBREAK);
    return 1;
}

/* ---- 16. moving the hero and monsters --------------------------------- */

EMSCRIPTEN_KEEPALIVE void
ext_op_hurtle(int dx, int dy, int range)
{
    hurtle(dx, dy, range, FALSE);
}

boolean ext_land_by_teleds = FALSE;   /* put_lregion_here() lands by teleds */
boolean ext_landed = FALSE;

/* api.teleport(x, y) (at 1) or api.teleport() */
EMSCRIPTEN_KEEPALIVE int
ext_op_teleport(int at, int x, int y)
{
    if (at) {
        if (!isok(x, y) || m_at(x, y)
            || !(ACCESSIBLE(levl[x][y].typ) || ext_float_at(x, y)))
            return 0;
        teleds(x, y, TELEDS_NO_FLAGS);
        return 1;
    }
    ext_land_by_teleds = TRUE;
    ext_landed = FALSE;
    place_lregion(svu.updest.lx, svu.updest.ly, svu.updest.hx, svu.updest.hy,
                  svu.updest.nlx, svu.updest.nly, svu.updest.nhx,
                  svu.updest.nhy, LR_UPTELE, (d_level *) 0);
    ext_land_by_teleds = FALSE;
    return ext_landed;
}

/* api.transfer: the landing square applied after goto_level */
static struct {
    boolean pending;
    coordxy x, y;
} transfer_at;

EMSCRIPTEN_KEEPALIVE int
ext_op_transfer(const char *levelid, const char *message, int at, int x,
                int y)
{
    d_level lev;

    if (!level_place(levelid, &lev) || on_level(&lev, &u.uz))
        return -1;
    if (u.utotype)
        return 0;
    schedule_goto(&lev, UTOTYPE_NONE, (char *) 0, *message ? message : 0);
    transfer_at.pending = at;
    transfer_at.x = x, transfer_at.y = y;
    return 1;
}

/* deferred_goto(), after goto_level() */
void
ext_transfer_landing(void)
{
    coord cc;
    coordxy x = transfer_at.x, y = transfer_at.y, ox = u.ux, oy = u.uy;

    if (!transfer_at.pending)
        return;
    transfer_at.pending = FALSE;
    if (!isok(x, y) || m_at(x, y)
        || !(ACCESSIBLE(levl[x][y].typ) || ext_float_at(x, y))) {
        if (!enexto(&cc, x, y, (struct permonst *) 0)) {
            impossible("extension hero transfer could not use its requested landing");
            return;
        }
        x = cc.x, y = cc.y;
    }
    u_on_newpos(x, y);
    newsym(ox, oy);
    newsym(x, y);
    gv.vision_full_recalc = 1;
    vision_recalc(0);
}

/* api.step: one square toward (x, y), no RNG */
EMSCRIPTEN_KEEPALIVE int
ext_op_step(int mid, int x, int y)
{
    struct monst *m = monster_by_id(mid);
    coordxy mx, my, nx, ny, bx = 0, by = 0;
    int dx, dy, best;

    if (!m || m->wormno || m->mtrapped || m == u.usteed || m == u.ustuck)
        return 0;
    mx = m->mx, my = m->my;
    best = dist2(mx, my, x, y);
    for (dy = -1; dy <= 1; dy++)
        for (dx = -1; dx <= 1; dx++) {
            int d;

            nx = mx + dx, ny = my + dy;
            if ((!dx && !dy) || !isok(nx, ny) || !goodpos(nx, ny, m, 0))
                continue;
            if (dx && dy && (IS_DOOR(levl[mx][my].typ)
                             || IS_DOOR(levl[nx][ny].typ)))
                continue;
            if ((d = dist2(nx, ny, x, y)) >= best)
                continue;
            best = d, bx = nx, by = ny;
        }
    if (!bx)
        return 0;
    remove_monster(mx, my);
    place_monster(m, bx, by);
    newsym(mx, my);
    newsym(bx, by);
    return 1;
}

/* api.shove: exactly to (x, y), as rloc_to() relocates a monster */
EMSCRIPTEN_KEEPALIVE int
ext_op_shove(int mid, int x, int y)
{
    struct monst *m = monster_by_id(mid);

    if (!m || m->wormno || m->mtrapped || m == u.usteed || m == u.ustuck
        || !isok(x, y) || u_at(x, y) || (m->mx == x && m->my == y)
        || !goodpos(x, y, m, 0))
        return 0;
    rloc_to(m, x, y);
    return 1;
}

/* ---- 17. api.monster.* ------------------------------------------------ */

EMSCRIPTEN_KEEPALIVE int
ext_op_monster_name(int mid, const char *text)
{
    struct monst *m = module_monster(mid);

    if (!m || !*text)
        return 0;
    (void) christen_monst(m, text);
    newsym(m->mx, m->my);
    return 1;
}

/* peaceful: 1 true, 0 false, -1 not given */
EMSCRIPTEN_KEEPALIVE int
ext_op_monster_create(const char *id, int peaceful, int tame, int x, int y)
{
    int mndx = ext_monster_by_id(id);
    struct monst probe, *m;

    json_reset();
    json_emit("null");
    if (mndx < 0 || !isok(x, y))
        return -1;
    probe = cg.zeromonst;
    probe.data = &mons[mndx];
    if (!goodpos(x, y, &probe, GP_AVOID_MONPOS))
        return 0;
    m = makemon(&mons[mndx], x, y,
                NO_MINVENT | MM_NOMSG | (peaceful == 0 ? MM_ANGRY : 0));
    if (!m)
        return 0;
    if (peaceful == 1 && !tame) {
        m->mpeaceful = 1;
        set_malign(m);
    }
    if (tame && !tamedog(m, (struct obj *) 0, FALSE)) {
        mongone(m);
        return 0;
    }
    ext_last_mon = m;
    json_reset();
    put_monster(m);
    return 0;
}

/* one inventory item for the monster just made (api.monster.create) */
EMSCRIPTEN_KEEPALIVE int
ext_op_monster_give(int mid, const char *id, int quantity, int spe, int buc)
{
    struct monst *m = monster_by_id(mid);
    int otyp = objtype_by_name(id);
    struct obj *o;

    if (!m || otyp < 0)
        return 0;
    o = mksobj(otyp, FALSE, FALSE);
    if (quantity > 0)
        o->quan = quantity;
    if (spe != -1000)
        o->spe = spe;
    set_buc(o, buc);
    o->owt = weight(o);
    (void) mpickobj(m, o);
    return 1;
}

EMSCRIPTEN_KEEPALIVE int
ext_op_monster_remove(int mid, int drop)
{
    struct monst *m = module_monster(mid);

    if (!m)
        return 0;
    if (drop)
        relobj(m, 1, FALSE);
    mongone(m);
    return 1;
}

EMSCRIPTEN_KEEPALIVE const char *
ext_op_monster_inventory(int mid)
{
    struct monst *m = module_monster(mid);
    struct obj *o;

    json_reset();
    json_emit("[");
    if (m)
        for (o = m->minvent; o; o = o->nobj) {
            if (o != m->minvent)
                json_emit(",");
            put_object(o);
        }
    json_emit("]");
    return jbuf;
}

EMSCRIPTEN_KEEPALIVE int
ext_op_monster_stow(int mid, int oid, int coid)
{
    struct monst *m = module_monster(mid);
    struct obj *o, *box = 0, *item = 0;
    struct ext_otype *t;

    if (!m || oid == coid)
        return 0;
    for (o = m->minvent; o; o = o->nobj) {
        if (o->o_id == (unsigned) oid)
            item = o;
        if (o->o_id == (unsigned) coid)
            box = o;
    }
    if (!item || !box || !Is_container(box) || box->otyp == BAG_OF_TRICKS
        || item->owornmask
        || ((t = ext_otype(box->otyp)) != 0 && !t->holds))
        return 0;
    obj_extract_self(item);
    (void) add_to_container(box, item);
    box->owt = weight(box);
    newsym(m->mx, m->my);
    return 1;
}

EMSCRIPTEN_KEEPALIVE int
ext_op_monster_take(int mid, int oid)
{
    struct monst *m = module_monster(mid);
    int where;
    struct obj *o = m ? find_object(oid, &where, 0) : 0, *top, *box;

    if (!o || where == 3 || where == 4 || o->owornmask)
        return 0;
    if (o->where == OBJ_INVENT) {
        freeinv(o);
    } else {
        top = outermost(o);
        box = (o->where == OBJ_CONTAINED) ? o->ocontainer : 0;
        obj_extract_self(o);
        if (box && reweigh_from(box)->where == OBJ_INVENT)
            update_inventory();
        if (top->where == OBJ_FLOOR)
            newsym(top->ox, top->oy);
    }
    (void) mpickobj(m, o);
    return 1;
}

EMSCRIPTEN_KEEPALIVE int
ext_op_monster_anger(int mid)
{
    struct monst *m = module_monster(mid);

    if (!m || !m->mpeaceful || m->mtame)
        return 0;
    m->mpeaceful = 0;
    set_malign(m);
    return 1;
}

EMSCRIPTEN_KEEPALIVE int
ext_op_monster_flee(int mid, int turns)
{
    struct monst *m = module_monster(mid);

    if (!m)
        return 0;
    monflee(m, turns, TRUE, FALSE);
    return 1;
}

EMSCRIPTEN_KEEPALIVE int
ext_op_monster_transfer(int mid, const char *levelid, int x, int y)
{
    struct monst *m;
    d_level lev;
    coord cc;

    if (!level_place(levelid, &lev))
        return -1;
    if (!isok(x, y))
        return 0;
    cc.x = x, cc.y = y;
    /* one already on its way: a new destination, arrival and square
       (migrate_to_level() keeps them in mux, muy and mtrack[]) */
    for (m = gm.migrating_mons; m; m = m->nmon)
        if (m->m_id == (unsigned) mid && ext_mtype(monsndx(m->data))) {
            m->mux = lev.dnum;
            m->muy = lev.dlevel;
            m->mtrack[0].x = MIGR_EXACT_XY;
            m->mtrack[1].x = x, m->mtrack[1].y = y;
            return 1;
        }
    if (!(m = module_monster(mid)))
        return 0;
    migrate_to_level(m, ledger_no(&lev), MIGR_EXACT_XY, &cc);
    return 1;
}

/* ---- 18. api.map.* that change the level ------------------------------ */

static boolean premap_skips(coordxy, coordxy);
static boolean in_the_way(coordxy, coordxy);

/* api.map.reveal: as premap_detect(), over a rectangle */
EMSCRIPTEN_KEEPALIVE void
ext_op_reveal(int x1, int y1, int x2, int y2)
{
    coordxy x, y;
    struct obj *o;
    struct trap *t;

    for (x = x1; x <= x2; x++)
        for (y = y1; y <= y2; y++) {
            if (!isok(x, y) || premap_skips(x, y))
                continue;
            levl[x][y].seenv = SVALL;
            if (!cansee(x, y))
                levl[x][y].waslit = TRUE;
            if (levl[x][y].typ == SDOOR)
                levl[x][y].wall_info = 0;
            map_background(x, y, 1);
            if ((o = sobj_at(BOULDER, x, y)) != 0)
                map_object(o, 1);
        }
    for (t = gf.ftrap; t; t = t->ntrap)
        if (t->tx >= x1 && t->tx <= x2 && t->ty >= y1 && t->ty <= y2) {
            t->tseen = 1;
            map_trap(t, 1);
        }
    for (x = x1; x <= x2; x++)
        for (y = y1; y <= y2; y++)
            if (isok(x, y) && (cansee(x, y) || u_at(x, y)))
                newsym(x, y);
}

/* detect.c's skip_premap_detect() */
static boolean
premap_skips(coordxy x, coordxy y)
{
    return levl[x][y].typ == STONE
           && (levl[x][y].wall_info & (W_NONDIGGABLE | W_NONPASSWALL)) != 0;
}

/* lock.c's obstructed(x, y, TRUE): what stops a door closing */
static boolean
in_the_way(coordxy x, coordxy y)
{
    struct monst *m = m_at(x, y);

    if (m && M_AP_TYPE(m) != M_AP_FURNITURE) {
        if (M_AP_TYPE(m) == M_AP_OBJECT)
            return TRUE;
        if (!canspotmon(m))
            map_invisible(x, y);
        return TRUE;
    }
    return OBJ_AT(x, y);
}

static boolean
is_wall_at(coordxy x, coordxy y)
{
    return isok(x, y) && IS_WALL(levl[x][y].typ);
}

/* api.map.setStructure: kind 0 VWALL, 1 HWALL, 2 IRONBARS, 3 SDOOR,
   4 closed, 5 locked, 6 open door */
EMSCRIPTEN_KEEPALIVE int
ext_op_set_structure(int x, int y, int kind)
{
    static const schar typs[] = { VWALL, HWALL, IRONBARS, SDOOR, DOOR, DOOR, DOOR };
    static const int masks[] = { 0, 0, 0, 0, D_CLOSED, D_LOCKED, D_ISOPEN };
    struct rm *lev = &levl[x][y];
    schar typ = typs[kind];
    int mask = masks[kind];

    if (!(lev->typ == STONE || lev->typ == VWALL || lev->typ == HWALL
          || lev->typ == SDOOR || lev->typ == DOOR || lev->typ == IRONBARS
          || lev->typ == ROOM || lev->typ == CORR || lev->typ == POOL
          || lev->typ == MOAT))
        return 0;
    if ((lev->typ == POOL || lev->typ == MOAT)
        && (u_at(x, y) || m_at(x, y) || ext_float_at(x, y) || OBJ_AT(x, y)))
        return 0;
    if (lev->typ == typ && lev->doormask == mask)
        return 0;
    if (kind != 6 && (u_at(x, y) || in_the_way(x, y)))
        return 0;
    (void) set_levltyp(x, y, typ);
    lev->doormask = mask; /* a wall's or bars' flags (wall_info) are cleared */
    if (typ == DOOR || typ == SDOOR) {
        lev->horizontal = (is_wall_at(x - 1, y) || is_wall_at(x + 1, y))
                          && !(is_wall_at(x, y - 1) && is_wall_at(x, y + 1));
    } else {
        lev->horizontal = (typ == HWALL);
    }
    recalc_block_point(x, y);
    gv.vision_full_recalc = 1;
    vision_recalc(0);
    newsym(x, y);
    return 1;
}

/* api.map.setTerrain: kind 0 floor, 1 pool, 2 moat */
EMSCRIPTEN_KEEPALIVE int
ext_op_set_terrain(int x, int y, int kind)
{
    static const schar typs[] = { ROOM, POOL, MOAT };
    struct rm *lev = &levl[x][y];
    schar typ = typs[kind];
    struct monst *m;

    if (!(lev->typ == STONE || lev->typ == ROOM || lev->typ == CORR
          || lev->typ == POOL || lev->typ == MOAT || lev->typ == VWALL
          || lev->typ == HWALL) || lev->typ == typ)
        return 0;
    (void) set_levltyp(x, y, typ);
    lev->flags = 0;
    lev->horizontal = 0;
    recalc_block_point(x, y);
    gv.vision_full_recalc = 1;
    if (typ != ROOM) {
        liquid_flow(x, y, typ, t_at(x, y), (char *) 0);
    } else if (u_at(x, y)) {
        (void) pooleffects(FALSE);
    } else if ((m = m_at(x, y)) != 0) {
        (void) minliquid(m);
    }
    vision_recalc(0);
    newsym(x, y);
    return 1;
}

/* ---- 19. the other hooks (API.md section 3) ---------------------------- */

/* door_message.  A door site wraps NetHack's own call that prints the line
   in DOOR_MSG(x, y, action, command, call) (ext.h), which marks the next
   line; vpline() hands that line, exactly as it would print it, to
   ext_door_line(), and prints the first non-empty line a listener returns
   in its place.  A line NetHack does not print reaches no listener. */
static struct {
    coordxy x, y;
    const char *action, *command; /* action 0: no line is marked */
} door_mark;

void
ext_door_mark(coordxy x, coordxy y, const char *action, const char *command)
{
    door_mark.x = x, door_mark.y = y;
    door_mark.action = action, door_mark.command = command;
}

const char *
ext_door_line(const char *line, char *buf)
{
    const char *action = door_mark.action;
    char *text;

    if (!action)
        return line;
    door_mark.action = 0; /* one line per mark */
    if (!heard("door_message"))
        return line;
    json_reset();
    json_emit("{");
    json_key("x", TRUE), json_int(door_mark.x);
    field_int("y", door_mark.y);
    put_level_name();
    field_str("action", action);
    field_str("command", door_mark.command);
    field_str("message", line);
    json_emit("}");
    if (dispatch("door_message") != EXT_STRING)
        return line;
    text = js_ext_query("text", 0, 0);
    (void) strncpy(buf, text, BUFSZ - 1);
    buf[BUFSZ - 1] = '\0';
    free(text);
    return buf;
}

/* { ...MonsterView, <key>: <value> } */
static int
monster_event(const char *event, struct monst *m, const char *key,
              const char *svalue, long ivalue)
{
    if (!heard(event))
        return EXT_PASS;
    json_reset();
    put_monster(m);
    if (key) {
        jlen--, jbuf[jlen] = 0;
        if (svalue)
            field_str(key, svalue);
        else
            field_int(key, ivalue);
        json_emit("}");
    }
    return dispatch(event);
}

/* attack_monster: asked only for a module monster */
int
ext_hook_attack_monster(struct monst *m, const char *kind)
{
    if (!m || !ext_mtype(monsndx(m->data)))
        return EXT_PASS;
    return monster_event("attack_monster", m, "kind", kind, 0);
}

/* hero_attack_monster: attack_monster first (for a module monster) */
int
ext_hook_hero_attack(struct monst *m, const char *kind)
{
    if (ext_hook_attack_monster(m, kind) == EXT_FALSE)
        return EXT_FALSE;
    return monster_event("hero_attack_monster", m, "kind", kind, 0);
}

int
ext_hook_monster_lifesave(struct monst *m)
{
    return monster_event("monster_lifesave", m, 0, 0, 0);
}

void
ext_hook_monster_killed(struct monst *m, const char *how)
{
    (void) monster_event("monster_killed", m, "how", how, 0);
}

int
ext_hook_chat(struct monst *m)
{
    return monster_event("chat", m, 0, 0, 0);
}

/* monster_action, for module monsters: phase "before" or "after" */
int
ext_hook_monster_action(struct monst *m, const char *phase)
{
    if (!ext_mtype(monsndx(m->data)))
        return EXT_PASS;
    return monster_event("monster_action", m, "phase", phase, 0);
}

int
ext_hook_monster_attack_hero(struct monst *m, int slot)
{
    if (!ext_mtype(monsndx(m->data)))
        return EXT_PASS;
    return monster_event("monster_attack_hero", m, "slot", 0, slot);
}

/* object_used: how is apply, dip, invoke, read, loot or broken */
int
ext_hook_object_used(struct obj *o, const char *how)
{
    if (!heard("object_used"))
        return EXT_PASS;
    json_reset();
    put_object(o);
    jlen--, jbuf[jlen] = 0;
    field_str("how", how);
    json_emit("}");
    return dispatch("object_used");
}

boolean
ext_module_object(struct obj *o)
{
    return o && ext_otype(o->otyp) != 0;
}

boolean
ext_invokable(struct obj *o)
{
    struct ext_otype *t = o ? ext_otype(o->otyp) : 0;

    return t && t->invokable;
}

/* pick_lock: target "door" or "box" */
int
ext_hook_pick_lock(struct obj *tool, struct obj *box, coordxy x, coordxy y)
{
    if (!heard("pick_lock"))
        return EXT_PASS;
    json_reset();
    json_emit("{");
    json_key("tool", TRUE);
    if (tool)
        put_object(tool);
    else
        json_emit("null");
    field_str("target", box ? "box" : "door");
    field_int("x", x);
    field_int("y", y);
    if (box) {
        json_key("object", FALSE);
        put_object(box);
    }
    json_emit("}");
    return dispatch("pick_lock");
}

/* pickup: the merged stack, with the number picked up */
void
ext_hook_pickup(struct obj *o, long count)
{
    if (!heard("pickup"))
        return;
    json_reset();
    put_object_n(o, count);
    (void) dispatch("pickup");
}

/* ---- 20. module types in NetHack's rules ------------------------------- */

/* a fixture's refusal line, or null */
const char *
ext_fixed(struct obj *o)
{
    struct ext_otype *t = o ? ext_otype(o->otyp) : 0;

    return (t && *t->fixed) ? t->fixed : 0;
}

/* a module type like a large box or a chest is a box (obj.h Is_box) */
boolean
ext_box_otyp(int otyp)
{
    struct ext_otype *t = ext_otype(otyp);

    return t && (t->like == LARGE_BOX || t->like == CHEST);
}

/* holds: false */
boolean
ext_holds_nothing(struct obj *o)
{
    struct ext_otype *t = o ? ext_otype(o->otyp) : 0;

    return t && !t->holds;
}

/* a module monster type's killer name, or null */
const char *
ext_killer(struct permonst *pm)
{
    struct ext_mtype *t = ext_mtype(monsndx(pm));

    return (t && *t->killer) ? t->killer : 0;
}

/* a module artifact declared identified: true */
boolean
ext_artifact_identified(int artinum)
{
    int i;

    for (i = 0; i < ext_narts; i++)
        if (ext_atypes[i].artinum == artinum)
            return ext_atypes[i].identified;
    return FALSE;
}

/* map_glyphinfo(): a module monster drawn in its type's color */
void
ext_monster_color(coordxy x, coordxy y, int glyph, glyph_info *gi)
{
    struct monst *m;

    if (!ext_nmons || !isok(x, y) || u_at(x, y) || Hallucination
        || !glyph_is_monster(glyph) || !(m = m_at(x, y))
        || !ext_mtype(monsndx(m->data)))
        return;
    if (glyph_to_mon(glyph) != ext_glyph_mon(monsndx(m->data)))
        return;
    gi->gm.sym.color = m->data->mcolor; /* tty draws black as dark gray */
}

/* bhitm()'s kind, by what hit: "magic:<effect>" */
const char *
ext_magic_kind(int otyp)
{
    switch (otyp) {
    case WAN_STRIKING: case SPE_FORCE_BOLT: return "magic:striking";
    case WAN_SLOW_MONSTER: case SPE_SLOW_MONSTER: return "magic:slow";
    case WAN_SPEED_MONSTER: case SPE_HASTE_SELF: return "magic:speed";
    case WAN_UNDEAD_TURNING: case SPE_TURN_UNDEAD: return "magic:turn-undead";
    case WAN_POLYMORPH: case SPE_POLYMORPH: case POT_POLYMORPH:
        return "magic:polymorph";
    case WAN_CANCELLATION: case SPE_CANCELLATION: return "magic:cancellation";
    case WAN_TELEPORTATION: case SPE_TELEPORT_AWAY:
        return "magic:teleportation";
    case WAN_MAKE_INVISIBLE: return "magic:invisibility";
    case WAN_LOCKING: case SPE_WIZARD_LOCK: return "magic:locking";
    case WAN_PROBING: return "magic:probing";
    case WAN_OPENING: case SPE_KNOCK: return "magic:opening";
    case SPE_HEALING: case SPE_EXTRA_HEALING: return "magic:healing";
    case WAN_LIGHT: case SPE_LIGHT: return "magic:light";
    case WAN_SLEEP: case SPE_SLEEP: return "magic:sleep";
    case SPE_STONE_TO_FLESH: return "magic:stone-to-flesh";
    case SPE_DRAIN_LIFE: return "magic:drain-life";
    default: return "magic:wand";
    }
}

/* dobuzz() at buzzmonst: a listener's false lets the ray pass */
boolean
ext_ray_refused(struct monst *m, int type)
{
    static const char *const rays[] = {
        "magic:magic-missile", "magic:fire", "magic:cold", "magic:sleep",
        "magic:death", "magic:lightning", "magic:poison-gas", "magic:acid"
    };
    const char *kind = rays[(abs(type) % 10) % 8];

    if (type >= 0)
        return ext_hook_hero_attack(m, kind) == EXT_FALSE;
    return ext_hook_attack_monster(m, kind) == EXT_FALSE;
}

/* monster_action around dochug(): "before" at its top (EXT_FALSE: the
   listener ran the turn; EXT_TRUE: the monster died) ... */
static boolean action_after = FALSE;

int
ext_monster_before(struct monst *m)
{
    int r;

    action_after = FALSE;
    if (!ext_nmons || !ext_mtype(monsndx(m->data)) || !heard("monster_action"))
        return EXT_PASS;
    r = ext_hook_monster_action(m, "before");
    if (r == EXT_FALSE)
        return EXT_FALSE;
    if (DEADMONSTER(m))
        return EXT_TRUE;
    action_after = TRUE;
    return EXT_PASS;
}

/* ... and "after", once dochug() has returned, if it is still here */
void
ext_monster_after(struct monst *m)
{
    if (!action_after)
        return;
    action_after = FALSE;
    if (!DEADMONSTER(m) && !mon_offmap(m))
        (void) ext_hook_monster_action(m, "after");
}

/* The `?` help menu's license notices (API.md "notices"), after "The
   NetHack license." in dohelp().  One is shown as display_file() shows the
   license: its text goes to a file in the playground, which the pager reads
   line by line (a final '\n' ends the last line) and which is then gone. */
#define EXT_NOTICE_FILE "extnotice"

int
ext_notice_count(void)
{
    char *s;
    int n;

    if (!ext_loaded)
        return 0;
    s = js_ext_query("notices", 0, 0);
    n = atoi(s);

    free(s);
    return n;
}

/* the title of notice k, in buf (BUFSZ) */
char *
ext_notice_title(int k, char *buf)
{
    char *s = js_ext_query("notice_title", k, 0);

    Strcpy(buf, s);
    free(s);
    return buf;
}

void
ext_show_notice(int k)
{
    char *text = js_ext_query("notice", k, 0);
    FILE *f = fopen(EXT_NOTICE_FILE, "w");

    if (f) {
        fputs(text, f);
        fclose(f);
        display_file(EXT_NOTICE_FILE, TRUE);
        (void) remove(EXT_NOTICE_FILE);
    }
    free(text);
}

/* ---- 21. NetHack's own save files (save.c, restore.c) ------------------ */

/* The extension part of a saved game, after everything else in it: the
   enabled modules with each one's api.state (JSON from the host), then
   every level's map descriptions.  A restore loads those modules as a new
   game does, their saved state replacing what install(api) set (API.md: a
   restored game loads the modules its save records). */
void
ext_save(NHFILE *nhfp)
{
    char *saved = js_ext_query("saved", 0, 0);
    struct map_description *d;
    int len = (int) strlen(saved), n = 0, k, v[6];

    Sfo_int(nhfp, &len, "ext-modules-length");
    if (len)
        Sfo_char(nhfp, saved, "ext-modules", len);
    free(saved);
    for (d = descs; d; d = d->next)
        n++;
    Sfo_int(nhfp, &n, "ext-descriptions");
    for (d = descs; d; d = d->next) {
        v[0] = d->lev.dnum, v[1] = d->lev.dlevel, v[2] = d->x, v[3] = d->y;
        v[4] = d->sym, v[5] = d->color;
        for (k = 0; k < 6; k++)
            Sfo_int(nhfp, &v[k], "ext-description");
        Sfo_char(nhfp, d->text, "ext-description-text", sizeof d->text);
    }
}

void
ext_restore(NHFILE *nhfp)
{
    struct map_description *d, **tail = &descs;
    int len = 0, n = 0, i, k, v[6];

    Sfi_int(nhfp, &len, "ext-modules-length");
    if (len > 0) {
        char *saved = (char *) alloc((unsigned) len + 1);

        Sfi_char(nhfp, saved, "ext-modules", len);
        saved[len] = '\0';
        js_ext_resume(saved);
        free(saved);
        ext_load_modules();
    }
    Sfi_int(nhfp, &n, "ext-descriptions");
    for (i = 0; i < n; i++) {
        d = (struct map_description *) alloc(sizeof *d);
        for (k = 0; k < 6; k++)
            Sfi_int(nhfp, &v[k], "ext-description");
        Sfi_char(nhfp, d->text, "ext-description-text", sizeof d->text);
        d->lev.dnum = v[0], d->lev.dlevel = v[1], d->x = v[2], d->y = v[3];
        d->sym = v[4], d->color = v[5];
        d->next = 0;
        *tail = d, tail = &d->next;
        ext_ndescs++;
    }
}

/* ---- 22. Livesnap (c/livesnap.c) ------------------------------------- */

/* "mod:<id>" for a module type, or null for a native one */
const char *
ext_object_key(int otyp)
{
    static char b[80];
    struct ext_otype *t = ext_otype(otyp);

    if (!t)
        return 0;
    Sprintf(b, "mod:%s", t->id);
    return b;
}

const char *
ext_monster_key(int mndx)
{
    static char b[80];
    struct ext_mtype *t = ext_mtype(mndx);

    if (!t)
        return 0;
    Sprintf(b, "mod:%s", t->id);
    return b;
}

const char *
ext_artifact_key(int artinum)
{
    static char b[80];
    const char *id = artifact_id(artinum);

    if (!id)
        return 0;
    Sprintf(b, "mod:%s", id);
    return b;
}

/* the native type a module object type is like */
int
ext_like_otyp(int otyp)
{
    struct ext_otype *t = ext_otype(otyp);

    return t ? t->like : otyp;
}

/* the current level's map descriptions, one by one (row-major order) */
int
ext_description_at(int i, int *x, int *y, const char **text, int *sym,
                   int *color)
{
    struct map_description *d, *pick = 0;
    int n = 0;
    coordxy cx, cy;

    for (cy = 0; cy < ROWNO; cy++)
        for (cx = 0; cx < COLNO; cx++)
            if ((d = desc_at(cx, cy)) != 0 && n++ == i) {
                pick = d;
                goto found;
            }
 found:
    if (!pick)
        return 0;
    *x = pick->x, *y = pick->y;
    *text = pick->text;
    *sym = pick->sym;
    *color = pick->color;
    return 1;
}
