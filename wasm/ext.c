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

/* What js/extensions.js answers for a hook (Module.nhExt.dispatch) is
   one of ext.h's EXT_PASS (no listener ended the loop), EXT_TRUE,
   EXT_FALSE, EXT_HANDLED (cmd_before), EXT_USED_UP (object_used) or
   EXT_STRING (door_message; the text is in ext_json()). */

/* ---- JSON out --------------------------------------------------------- */

static char *jbuf;
static size_t jlen, jcap;

static void
jput(const char *s)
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
jreset(void)
{
    jlen = 0;
    jput("");
}

static void
jint(long v)
{
    char b[32];

    Sprintf(b, "%ld", v);
    jput(b);
}

static void
jstr(const char *s)
{
    char b[8];

    if (!s) {
        jput("null");
        return;
    }
    jput("\"");
    for (; *s; s++) {
        unsigned char c = (unsigned char) *s;

        if (c == '"' || c == '\\') {
            b[0] = '\\', b[1] = c, b[2] = 0;
        } else if (c < 0x20) {
            Sprintf(b, "\\u%04x", c);
        } else {
            b[0] = c, b[1] = 0;
        }
        jput(b);
    }
    jput("\"");
}

/* key:value pairs; `first` decides the comma */
static void
jkey(const char *k, boolean first)
{
    if (!first)
        jput(",");
    jstr(k);
    jput(":");
}
#define JINT(k, v) (jkey(k, FALSE), jint((long) (v)))
#define JBOOL(k, v) (jkey(k, FALSE), jput((v) ? "true" : "false"))
#define JSTR(k, v) (jkey(k, FALSE), jstr(v))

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
} ext_br;

EMSCRIPTEN_KEEPALIVE void
ext_set_branch(int module, const char *name, const char *rules)
{
    ext_br.active = TRUE;
    ext_br.module = module;
    Strcpy(ext_br.name, name);
    Strcpy(ext_br.rules, rules);
    ext_br.nlevels = 0;
}

EMSCRIPTEN_KEEPALIVE void
ext_add_branch_level(const char *id, const char *name)
{
    if (ext_br.nlevels >= EXT_MAX_LEVELS)
        return;
    Strcpy(ext_br.ids[ext_br.nlevels], id);
    Strcpy(ext_br.names[ext_br.nlevels], name);
    ext_br.nlevels++;
}

boolean
ext_branch_active(void)
{
    return ext_br.active;
}

/* init_dungeons(): rewrite dungeon.lua's Sokoban entry (API.md "Replacing
   Sokoban during dungeon setup") in the Lua state that read it. */
void
ext_rewrite_dungeon(lua_State *L)
{
    char code[2048];
    int i, n = ext_br.nlevels;

    if (!ext_br.active)
        return;
    Strcpy(code, "for i, d in ipairs(dungeon) do if d.name == 'Sokoban' then "
                 "dungeon[i] = { name = 'Sokoban', base = ");
    Sprintf(eos(code), "%d, alignment = 'neutral', flags = { 'mazelike' }, "
                       "entry = -1, levels = {", n);
    for (i = 0; i < n; i++)
        Sprintf(eos(code), " { name = '%s', base = %d },", ext_br.ids[i],
                n - i);
    Strcat(code, " } } end end");
    if (luaL_loadstring(L, code) != LUA_OK || lua_pcall(L, 0, 0, 0) != LUA_OK)
        panic("extension branch: %s", lua_tostring(L, -1));
}

static boolean
in_branch(d_level *lev)
{
    return ext_br.active && In_sokoban(lev);
}

/* The branch level's index in definition.levels (entry = 0), or -1. */
int
ext_level_index(d_level *lev)
{
    int i;

    if (!in_branch(lev))
        return -1;
    i = ext_br.nlevels - lev->dlevel;
    return (i >= 0 && i < ext_br.nlevels) ? i : -1;
}

const char *
ext_level_id(d_level *lev)
{
    int i = ext_level_index(lev);

    return i < 0 ? 0 : ext_br.ids[i];
}

static int
level_by_id(const char *id)
{
    int i;

    for (i = 0; i < ext_br.nlevels; i++)
        if (!strcmp(ext_br.ids[i], id))
            return i;
    return -1;
}

/* The name the game prints for dungeon dnum (svd.dungeons[].dname keeps
   "Sokoban", by which NetHack finds the branch). */
const char *
ext_dname(int dnum)
{
    if (ext_br.active && dnum == sokoban_dnum)
        return ext_br.name;
    return svd.dungeons[dnum].dname;
}

/* Before a noun: "The Foo walls", "completed 2nd Foo level". */
const char *
ext_dname_noun(int dnum)
{
    const char *s = ext_dname(dnum);

    return !strncmp(s, "The ", 4) ? s + 4 : s;
}

/* A level's label in the wizard menus: its displayName. */
const char *
ext_proto_name(const char *proto)
{
    int i = ext_br.active ? level_by_id(proto) : -1;

    return i < 0 ? proto : ext_br.names[i];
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
    if (!ext_br.active || level_by_id(name) < 0)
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

EMSCRIPTEN_KEEPALIVE int
ext_op_des(const char *code, int kind)
{
    lua_State *L = build_L;

    if (!L)
        return -1;
    ext_last_obj = 0;
    ext_last_mon = 0;
    if (luaL_loadbuffer(L, code, strlen(code), "=extension") != LUA_OK) {
        impossible("extension des: %s", lua_tostring(L, -1));
        lua_pop(L, 1);
        return -1;
    }
    if (nhl_pcall_handle(L, 0, 0, "extension", NHLpa_impossible))
        return -1;
    jreset();
    if (kind == 1 && ext_last_obj)
        put_object(ext_last_obj);
    else if (kind == 2 && ext_last_mon)
        put_monster(ext_last_mon);
    else
        jput("null");
    return 0;
}

/* The object or monster a des.* callback is about. */
EMSCRIPTEN_KEEPALIVE int
ext_callback_subject(int kind)
{
    jreset();
    if (kind == 1 && ext_last_obj)
        put_object(ext_last_obj);
    else if (kind == 2 && ext_last_mon)
        put_monster(ext_last_mon);
    else
        jput("null");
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

    if (!ext_br.active || ext_level_index(&u.uz) < 0)
        return FALSE;
    r = js_ext_query("float", x, y);
    yes = (*r == 'y');
    free(r);
    return yes;
}

/* ---- 5. map descriptions ---------------------------------------------- */

struct ext_desc {
    struct ext_desc *next;
    d_level lev;
    coordxy x, y;
    short sym;          /* defsyms index + 1, or -(literal char), or 0 */
    short color;        /* CLR_*, or NO_COLOR for the background's own */
    char text[161];
};
static struct ext_desc *descs = 0;
int ext_ndescs = 0;

static struct ext_desc *
desc_at(coordxy x, coordxy y)
{
    struct ext_desc *d;

    for (d = descs; d; d = d->next)
        if (d->x == x && d->y == y && on_level(&d->lev, &u.uz))
            return d;
    return 0;
}

static int
set_desc(coordxy x, coordxy y, const char *text, int sym, int color)
{
    struct ext_desc *d = desc_at(x, y), **pp;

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
        d = (struct ext_desc *) alloc(sizeof *d);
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

/* map_glyphinfo(): a described square shows its symbol while the glyph
   there is the square's own background */
void
ext_desc_glyphinfo(coordxy x, coordxy y, int glyph, glyph_info *gi)
{
    struct ext_desc *d;
    int back;

    if (!ext_ndescs || !isok(x, y) || !(d = desc_at(x, y)) || !d->sym)
        return;
    back = back_to_glyph(x, y);
    if (glyph != back
        && !(glyph == cmap_to_glyph(S_darkroom)
             && back == cmap_to_glyph(S_room)))
        return;
    if (d->sym > 0) {
        gi->gm.sym.symidx = d->sym - 1 + SYM_OFF_P;
        gi->ttychar = gs.showsyms[gi->gm.sym.symidx];
    } else {
        gi->ttychar = -d->sym;
    }
    if (d->color != NO_COLOR)
        gi->gm.sym.color = d->color;
}

/* reflection overlays (api.map.reflect) are transient */
void
ext_clear_reflections(void)
{
}

/* farlook: the text in place of a map symbol's explanation */
const char *
ext_desc_text(coordxy x, coordxy y)
{
    struct ext_desc *d = ext_ndescs ? desc_at(x, y) : 0;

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

static void
put_object(struct obj *o)
{
    struct ext_otype *t = ext_otype(o->otyp);
    char cls[2];

    cls[0] = def_oc_syms[(int) objects[o->otyp].oc_class].sym, cls[1] = 0;
    jput("{");
    jkey("oid", TRUE), jint(o->o_id);
    JSTR("id", OBJ_NAME(objects[o->otyp]));
    JSTR("type", t ? t->id : OBJ_NAME(objects[o->otyp]));
    JINT("quantity", o->quan);
    JSTR("class", cls);
    JSTR("material", materialnm[objects[o->otyp].oc_material]);
    JSTR("called", has_oname(o) ? ONAME(o) : (char *) 0);
    JINT("eroded", o->oeroded);
    JSTR("artifact", o->oartifact ? artifact_id(o->oartifact) : (char *) 0);
    JBOOL("locked", o->olocked);
    JBOOL("broken", o->obroken);
    jput("}");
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

    jput("{");
    jkey("mid", TRUE), jint(m->m_id);
    JSTR("name", mon_name(m->data));
    JSTR("type", t ? t->id : mon_name(m->data));
    JSTR("called", has_mgivenname(m) ? MGIVENNAME(m) : (char *) 0);
    JINT("x", m->mx);
    JINT("y", m->my);
    JBOOL("peaceful", m->mpeaceful);
    JBOOL("tame", m->mtame);
    jput("}");
}

static void
put_xy(const char *k, coordxy x, coordxy y, boolean first)
{
    jkey(k, first);
    jput("{");
    jkey("x", TRUE), jint(x);
    JINT("y", y);
    jput("}");
}

/* "dungeon:<dnum>:<dlevel>" */
static void
put_place(const char *k, d_level *lev)
{
    char b[64];

    Sprintf(b, "dungeon:%d:%d", lev->dnum, lev->dlevel);
    JSTR(k, b);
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
    jreset();
    jput("{");
    if (oid) {
        jkey("carries", TRUE), jput(carried_somewhere(gi.invent, oid)
                                    ? "true" : "false");
        first = FALSE;
    }
    jkey("x", first), jint(u.ux);
    JINT("y", u.uy);
    JBOOL("blind", Blind);
    JBOOL("hallucinating", Hallucination);
    JINT("dex", ACURR(A_DEX));
    JINT("cha", ACURR(A_CHA));
    JBOOL("female", flags.female);
    JSTR("role", gu.urole.name.m);
    jkey("inventory", FALSE), jput("[");
    for (o = gi.invent; o; o = o->nobj) {
        if (o != gi.invent)
            jput(",");
        put_object(o);
        jlen--, jbuf[jlen] = 0; /* reopen the object for "lit" */
        JBOOL("lit", o->lamplit);
        jput("}");
    }
    jput("]");
    JBOOL("amulet", u.uhave.amulet);
    JSTR("dungeon", svd.dungeons[u.uz.dnum].dname);
    JSTR("level", lev);
    put_place("place", &u.uz);
    JSTR("zone", zone);
    jput("}");
    return jbuf;
}

/* api.monsters(): every monster the hero can spot, fmon order */
EMSCRIPTEN_KEEPALIVE const char *
ext_op_monsters(void)
{
    struct monst *m;
    boolean any = FALSE;

    jreset();
    jput("[");
    for (m = fmon; m; m = m->nmon) {
        if (DEADMONSTER(m) || !canspotmon(m))
            continue;
        if (any)
            jput(",");
        put_monster(m);
        any = TRUE;
    }
    jput("]");
    return jbuf;
}

/* api.objects_at(x, y): floor objects, oldest placed first */
EMSCRIPTEN_KEEPALIVE const char *
ext_op_objects_at(int x, int y)
{
    struct obj *o, *pile[512];
    int n = 0;

    jreset();
    jput("[");
    if (isok(x, y))
        for (o = svl.level.objects[x][y]; o && n < 512; o = o->nexthere)
            pile[n++] = o;
    while (n-- > 0) {
        put_object(pile[n]);
        if (n)
            jput(",");
    }
    jput("]");
    return jbuf;
}

EMSCRIPTEN_KEEPALIVE const char *
ext_op_monster_at(int x, int y)
{
    struct monst *m = isok(x, y) ? m_at(x, y) : 0;

    jreset();
    if (m && !DEADMONSTER(m))
        put_monster(m);
    else
        jput("null");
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
    jreset();
    jput("{");
    jkey("glyph", TRUE), jint(lev->glyph);
    JINT("typ", lev->typ);
    JSTR("typ_name", levltyp_to_name(lev->typ));
    JSTR("mapchr", ch);
    JINT("seenv", lev->seenv);
    JBOOL("horizontal", lev->horizontal);
    JBOOL("lit", lev->lit);
    JBOOL("waslit", lev->waslit);
    JINT("roomno", lev->roomno);
    JBOOL("edge", lev->edge);
    JBOOL("candig", lev->candig);
    JBOOL("has_trap", t_at(x, y) != 0);
    jkey("flags", FALSE), jput("{");
    if (IS_DOOR(lev->typ)) {
        jkey("nodoor", TRUE), jput(lev->flags == D_NODOOR ? "true" : "false");
        JBOOL("broken", lev->flags & D_BROKEN);
        JBOOL("isopen", lev->flags & D_ISOPEN);
        JBOOL("closed", lev->flags & D_CLOSED);
        JBOOL("locked", lev->flags & D_LOCKED);
        JBOOL("trapped", lev->flags & D_TRAPPED);
    } else if (IS_ALTAR(lev->typ)) {
        jkey("shrine", TRUE), jput((lev->flags & AM_SHRINE) ? "true" : "false");
    } else if (IS_THRONE(lev->typ)) {
        jkey("looted", TRUE), jput((lev->flags & T_LOOTED) ? "true" : "false");
    } else if (lev->typ == TREE) {
        jkey("looted", TRUE), jput((lev->flags & TREE_LOOTED) ? "true" : "false");
        JBOOL("swarm", lev->flags & TREE_SWARM);
    } else if (IS_FOUNTAIN(lev->typ)) {
        jkey("looted", TRUE), jput((lev->flags & F_LOOTED) ? "true" : "false");
        JBOOL("warned", lev->flags & F_WARNED);
    } else if (IS_SINK(lev->typ)) {
        jkey("pudding", TRUE), jput((lev->flags & S_LPUDDING) ? "true" : "false");
        JBOOL("dishwasher", lev->flags & S_LDWASHER);
        JBOOL("ring", lev->flags & S_LRING);
    } else if ((lev->typ == STAIRS || lev->typ == LADDER)
               && (sway = stairway_at(x, y)) != 0) {
        jkey("up", TRUE), jput(sway->up ? "true" : "false");
    }
    jput("}}");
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
    JSTR("level", ext_level_id(&u.uz));
}

int
ext_hook_cmd_before(const char *command)
{
    if (!heard("cmd_before"))
        return EXT_PASS;
    jreset();
    jstr(command);
    return dispatch("cmd_before");
}

/* hero_step, hero_bump, hero_kick: { from, to, level } */
int
ext_hook_move(const char *event, coordxy tx, coordxy ty)
{
    if (!heard(event))
        return EXT_PASS;
    jreset();
    jput("{");
    put_xy("from", u.ux, u.uy, TRUE);
    put_xy("to", tx, ty, FALSE);
    put_level_name();
    jput("}");
    return dispatch(event);
}

int
ext_hook_hero_climb(void)
{
    if (!heard("hero_climb"))
        return EXT_PASS;
    jreset();
    jput("{");
    put_xy("at", u.ux, u.uy, TRUE);
    put_level_name();
    jput("}");
    return dispatch("hero_climb");
}

void
ext_hook_level_leave(void)
{
    if (!heard("level_leave"))
        return;
    jreset();
    jput("null");
    (void) dispatch("level_leave");
}

void
ext_hook_level_travel(d_level *from, boolean new_level)
{
    if (!heard("level_travel"))
        return;
    jreset();
    jput("{\"from\":{");
    jkey("dnum", TRUE), jint(from->dnum);
    JINT("dlevel", from->dlevel);
    jput("},\"to\":{");
    jkey("dnum", TRUE), jint(u.uz.dnum);
    JINT("dlevel", u.uz.dlevel);
    JINT("x", u.ux);
    JINT("y", u.uy);
    jput("}");
    JBOOL("new_level", new_level);
    jput("}");
    (void) dispatch("level_travel");
}

void
ext_hook_end_turn(void)
{
    if (!heard("end_turn"))
        return;
    jreset();
    jput("{");
    jkey("timeSpent", TRUE), jput(svc.context.move ? "true" : "false");
    jput("}");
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
