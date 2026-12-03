/* livesnap.c — Livesnap portable saves (phase2/state/FIELDS.md).
 *
 * A Livesnap record is the whole game at a command boundary, described by
 * meaning rather than by memory layout: the global part (hero, dungeon,
 * knowledge, RNG streams, command context, message history ...), one part
 * per generated level (map, rooms, monsters, objects, traps ...), and the
 * presentation part (what the message window and map show).
 *
 * ext_livesnap_export() writes the "game" bundle of a record as JSON text,
 * reading NetHack's own structures; FIELDS.md names each wire field and the
 * C member it comes from, and the comments below cite its sections.  Keys
 * of the ruleset (object, monster, property, skill names ...) come from
 * livesnap-tables.{h,c}, generated from the kit's registry.  The current
 * level is read live; every other level is written when the hero leaves it
 * (goto_level() calls ext_livesnap_leave_level() before savelev()), as its
 * level file keeps it unchanged until he comes back.
 *
 * js/livesnap.js wraps the bundle into the session record;
 * livesnap-import.c is the way back.
 */

#include "hack.h"
#include "dlb.h"
#include "isaac64.h"
#include "func_tab.h"
#include "wintty.h"
#include "livesnap-tables.h"
#include "livesnap.h"
#include <emscripten.h>


/* ---- what this file uses before defining it ------------------------------ */

/* State NetHack keeps in function-static or file-static variables that a
   Livesnap record carries (sections 12.1, 12.2); collected here. */
struct ext_statics {
    int mkobj_trap_warnings;
    unsigned last_boulder_oid;
    long last_boulder_move, noise_move, wail_move, shk_follow_move,
        pick_complaint_move, returning_weapon_move, siege_move,
        cannibal_move;
    boolean noise_far, deferred_decor, whatdoes_intro, version_initialized,
        simple_options_help, cleaver_clockwise;
    int saved_hunger_category; /* -1: none pending */
    int unsafe_wait_count, unsafe_search_count, msg_recall_offset;
    const char *last_msg_kind;
    unsigned last_hider;
    int warn_artifact_count, autoselect_hint1, autoselect_hint2;
    int delayed_shape, last_decor, nwishes;
    char wishes[20][BUFSZ];
};

static const char *hunger_key(int);
static const char *level_name(int);
static void put_price_bounds(int);
static void put_level_memory(mapseen *);
static const char *ext_oracle_key(int);
static void put_trait_set(const char *, unsigned long);
static void put_prize(const char *, unsigned, int);
static void put_lock_attempt(void);
static void put_generated_levels(void);
static void put_light_source(light_source *, boolean);
static void put_light_id(light_source *);
static void put_timer(timer_element *);
static void put_terrain_flag_state(int, int);
static const char *const engraving_types[] = { "", "dust", "engraving",
                                                "burn", "mark", "blood",
                                                "headstone" };
static unsigned long long ext_game_seed(void);
static boolean ext_plane_bubble_up(void);
extern boolean ext_quest_text_loaded(void);   /* questpgr.c */
static const char *ext_message_window_text(void);
static struct ext_statics *ext_statics(void);
extern long ext_align_oldmoves;
extern s_level *ext_align_lev;
extern int ext_worm_segments(int, coord *, int, long *);  /* worm.c */
extern int ext_oracle_index(int);                         /* rumors.c */
extern NhRegion *ext_region(int);                       /* region.c */
extern int ext_like_otyp(int);                 /* ext.c */
extern void ext_put_level_extensions(void);    /* ext.c: map descriptions */
extern int ext_like_mndx(int), ext_added_type(int, int); /* ext.c */

/* ---- JSON writing ------------------------------------------------------ */

static char *out;
static size_t olen, ocap;
static int jdepth;
static unsigned char need_comma[128];
static boolean after_key;

static void
raw(const char *s)
{
    size_t n = strlen(s);

    if (olen + n + 1 > ocap) {
        ocap = (olen + n + 1) * 2 + 4096;
        out = (char *) realloc(out, ocap);
    }
    memcpy(out + olen, s, n + 1);
    olen += n;
}

/* the comma before a value, unless it follows its key */
static void
value_sep(void)
{
    if (after_key) {
        after_key = FALSE;
        return;
    }
    if (need_comma[jdepth])
        raw(",");
    need_comma[jdepth] = 1;
}

static void
str_raw(const char *s)
{
    char b[8];

    raw("\"");
    for (; *s; s++) {
        unsigned char c = (unsigned char) *s;

        if (c == '"' || c == '\\') {
            b[0] = '\\', b[1] = c, b[2] = 0;
        } else if (c < 0x20) {
            Sprintf(b, "\\u%04x", c);
        } else {
            b[0] = c, b[1] = 0;
        }
        raw(b);
    }
    raw("\"");
}

static void
key(const char *k)
{
    value_sep();
    str_raw(k);
    raw(":");
    after_key = TRUE;
}

static void
obj_begin(void)
{
    value_sep();
    raw("{");
    need_comma[++jdepth] = 0;
}

static void
obj_end(void)
{
    raw("}");
    jdepth--;
}

static void
arr_begin(void)
{
    value_sep();
    raw("[");
    need_comma[++jdepth] = 0;
}

static void
arr_end(void)
{
    raw("]");
    jdepth--;
}

static void
v_int(long v)
{
    char b[32];

    value_sep();
    Sprintf(b, "%ld", v);
    raw(b);
}

/* int64 fields are decimal strings */
static void
v_i64(long long v)
{
    char b[32];

    value_sep();
    Sprintf(b, "\"%lld\"", v);
    raw(b);
}

static void
v_u64hex(unsigned long long v)
{
    char b[32];

    value_sep();
    Sprintf(b, "\"%016llx\"", v);
    raw(b);
}

static void
v_str(const char *s)
{
    value_sep();
    if (s)
        str_raw(s);
    else
        raw("null");
}

static void
v_bool(boolean b)
{
    value_sep();
    raw(b ? "true" : "false");
}

static void
v_null(void)
{
    value_sep();
    raw("null");
}

static void
v_coord(int x, int y)
{
    arr_begin();
    v_int(x);
    v_int(y);
    arr_end();
}

#define KI(k, v) (key(k), v_int((long) (v)))
#define K64(k, v) (key(k), v_i64((long long) (v)))
#define KS(k, v) (key(k), v_str(v))
#define KB(k, v) (key(k), v_bool((v) ? TRUE : FALSE))
#define KN(k) (key(k), v_null())
#define KC(k, x, y) (key(k), v_coord((x), (y)))

/* "<prefix>:<n>" */
static void
v_id(const char *prefix, long n)
{
    char b[64];

    Sprintf(b, "%s:%ld", prefix, n);
    v_str(b);
}

/* { "$ref": "#/entities/<kind>/<prefix>:<n>" } within the part */
static void
v_ref(const char *kind, const char *prefix, long n)
{
    char b[96];

    Sprintf(b, "#/entities/%s/%s:%ld", kind, prefix, n);
    obj_begin();
    key("$ref");
    v_str(b);
    obj_end();
}

/* a ruleset key from a table, or null out of range */
static const char *
tbl(const char *const *t, int n, int i)
{
    return (i >= 0 && i < n) ? t[i] : 0;
}

#define OBJKEY(otyp) ls_object_key(otyp)
#define MONKEY(mndx) ls_monster_key(mndx)

static const char *
valkey(const struct ls_valkey *t, long v)
{
    for (; t->key; t++)
        if (t->value == v)
            return t->key;
    return 0;
}

/* ---- names of things, module types included ---------------------------- */

extern const char *ext_object_key(int);   /* ext.c: "mod:<id>" or null */
extern const char *ext_monster_key(int);
extern const char *ext_artifact_key(int);

static const char *
ls_object_key(int otyp)
{
    const char *k = ext_object_key(otyp);

    return k ? k : tbl(LSK_OBJECT, LSK_OBJECT_N, otyp);
}

static const char *
ls_monster_key(int mndx)
{
    const char *k = ext_monster_key(mndx);

    return k ? k : tbl(LSK_MONSTER, LSK_MONSTER_N, mndx);
}

static const char *
ls_artifact_key(int a)
{
    const char *k = ext_artifact_key(a);

    return k ? k : tbl(LSK_ARTIFACT, LSK_ARTIFACT_N, a);
}

static const char *
alignment_key(aligntyp a)
{
    return valkey(LSK_ALIGNMENT, (long) a);
}

/* level:<ledger> */
static void
v_level(d_level *lev)
{
    if (!lev || lev->dlevel <= 0)
        v_null();
    else
        v_id("level", ledger_no(lev));
}

/* ---- 4.2-4.5: identity, time, RNG, player ----------------------------- */

extern isaac64_ctx *ext_rng_context(int which);   /* rnd.c: 0 core, 1 disp */
extern long ext_branch_count(void);                /* dungeon.c */

static void
put_identity(void)
{
    key("identity");
    obj_begin();
    KS("gameId", "game:teleport");
    K64("nextEntity", svc.context.ident);
    K64("nextTimer", svt.timer_id);
    K64("nextLightSource", svc.context.ident);
    K64("nextDungeonBranch", ext_branch_count());
    K64("heroSequence", gh.hero_seq);
    obj_end();
}

static void
put_time(void)
{
    struct tm *t;
    time_t utc = ubirthday;
    char b[32];

    key("time");
    obj_begin();
    K64("moves", svm.moves);
    K64("turnSequence", svm.moves);
    K64("elapsedSimulationSeconds", 0);
    t = gmtime(&utc);
    Sprintf(b, "%04d-%02d-%02dT%02d:%02d:%02dZ", t->tm_year + 1900,
            t->tm_mon + 1, t->tm_mday, t->tm_hour, t->tm_min, t->tm_sec);
    KS("birthDatetime", b);
    K64("realTimeSeconds", 0);
    obj_end();
}

static void
put_rng_stream(const char *name, isaac64_ctx *c)
{
    int i;

    key(name);
    obj_begin();
    KS("algorithm", "isaac64");
    KI("algorithmVersion", 1);
    KS("wordEncoding", "u64-lower-hex-16");
    key("accumulator"), v_u64hex(c->a);
    key("lastResult"), v_u64hex(c->b);
    key("counter"), v_u64hex(c->c);
    KI("remaining", c->n);
    key("memory");
    arr_begin();
    for (i = 0; i < ISAAC64_SZ; i++)
        v_u64hex(c->m[i]);
    arr_end();
    key("results");
    arr_begin();
    for (i = 0; i < ISAAC64_SZ; i++)
        v_u64hex(c->r[i]);
    arr_end();
    obj_end();
}

extern void ext_fresh_rng(isaac64_ctx *);   /* rnd.c: seeded, untouched */

static void
put_rng(void)
{
    isaac64_ctx fresh;

    key("rng");
    obj_begin();
    put_rng_stream("core", ext_rng_context(0));
    put_rng_stream("display", ext_rng_context(1));
    ext_fresh_rng(&fresh);
    put_rng_stream("lua", &fresh);
    obj_end();
}

static const char *
gender_key(int female)
{
    return female ? "female" : "male";
}

static void
put_player(void)
{
    char seed[32];

    key("player");
    obj_begin();
    KS("name", svp.plname);
    KS("role", tbl(LSK_ROLE, LSK_ROLE_N, flags.initrole));
    KS("race", tbl(LSK_RACE, LSK_RACE_N, flags.initrace));
    KS("gender", gender_key(flags.female));
    KS("initialGender", gender_key(flags.initgend));
    KS("alignment", alignment_key(aligns[flags.initalign].value));
    KS("characterCode", svp.pl_character);
    key("preferredPet");
    switch (gp.preferred_pet) {
    case 'd':
        v_str("little dog");
        break;
    case 'c':
        v_str("kitten");
        break;
    case 'h':
        v_str("pony");
        break;
    default:
        v_null();
    }
    KS("dogName", gd.dogname);
    KS("catName", gc.catname);
    KS("horseName", gh.horsename);
    KS("fruitName", svp.pl_fruit);
    Sprintf(seed, "%llu", (unsigned long long) ext_game_seed());
    KS("gameSeed", seed);
    obj_end();
}

/* ---- 4.6: GameplayFlags ------------------------------------------------- */

static const char *
disclosure(char c)
{
    switch (c) {
    case '-': return "never";
    case '+': return "always";
    case 'y': return "prompt yes";
    case '#': return "always choose order";
    case '?': return "prompt choose order";
    default: return "prompt no";
    }
}

static void
class_list(const char *k, const char *classes)
{
    key(k);
    arr_begin();
    for (; *classes; classes++)
        v_str(tbl(LSK_OBJCLASS, LSK_OBJCLASS_N, (int) *classes));
    arr_end();
}

static const char *
message_action(int msgtype)
{
    switch (abs(msgtype)) { /* hide_unhide_msgtypes() negates for a while */
    case MSGTYP_NOREP: return "suppress repeats";
    case MSGTYP_NOSHOW: return "hide";
    case MSGTYP_STOP: return "stop for acknowledgement";
    default: return "show";
    }
}

static void
put_binding(uchar k, const char *command)
{
    char spelled[QBUFSZ];

    obj_begin();
    KS("key", key2txt(k, spelled));
    KS("command", command);
    obj_end();
}

/* The rc file's rule lists, each in the order the game tests them: the
   AUTOPICKUP_EXCEPTION and MSGTYPE chains, and the BIND and AUTOCOMPLETE
   changes that C's own option writer lists (get_changed_key_binds(),
   all_options_autocomplete()). */
static void
put_rule_lists(void)
{
    struct autopickup_exception *ape;
    struct plinemsg_type *mt;
    struct Cmd_bind *b;
    const struct ext_func_tab *ec;
    uchar bound[256];
    char command[BUFSZ];

    key("autopickupExceptions"), arr_begin();
    for (ape = ga.apelist; ape; ape = ape->next) {
        obj_begin();
        KS("pattern", ape->pattern);
        KS("action", ape->grab ? "always pick up" : "never pick up");
        obj_end();
    }
    arr_end();
    key("messageRules"), arr_begin();
    for (mt = gp.plinemsg_types; mt; mt = mt->next) {
        obj_begin();
        KS("pattern", mt->pattern);
        KS("action", message_action(mt->msgtype));
        obj_end();
    }
    arr_end();
    key("commandBindings"), arr_begin();
    (void) memset(bound, 0, sizeof bound);
    for (b = gc.Cmd.cmdbinds; b; b = b->next) {
        bound[b->key] = 1;
        if (!b->userbind || !b->cmd || b->cmd->key == b->key)
            continue;
        if (b->cmd->flags & CMD_PARAM)
            Snprintf(command, sizeof command, "%s(%s)", b->cmd->ef_txt,
                     b->param ? b->param : "");
        else
            Strcpy(command, b->cmd->ef_txt);
        put_binding(b->key, command);
    }
    for (ec = extcmdlist; ec->ef_txt; ec++)
        if (ec->key && !bound[ec->key])
            put_binding(ec->key, "nothing");
    arr_end();
    key("commandAutocompletions"), arr_begin();
    for (ec = extcmdlist; ec->ef_txt; ec++)
        if (ec->flags & AUTOCOMP_ADJ) {
            obj_begin();
            KS("command", ec->ef_txt);
            KB("enabled", (ec->flags & AUTOCOMPLETE) != 0);
            obj_end();
        }
    arr_end();
}

static void
put_gameplay_flags(void)
{
    char b[32];
    static const char *const layouts[] = {
        "vi", "numeric keypad", "numeric keypad with pc compatibility",
        "phone keypad", "phone keypad with pc compatibility"
    };

    key("gameplayFlags");
    obj_begin();
    KB("acoustics", flags.acoustics);
    KB("autoDig", flags.autodig);
    KB("autoQuiver", flags.autoquiver);
    KB("autoOpen", flags.autoopen);
    KB("beginner", flags.beginner);
    KB("mailEnabled", flags.biff);
    KB("bonesEnabled", flags.bones);
    KB("confirmTameAttack", flags.confirm);
    KB("debugMode", flags.debug);
    KB("exploreMode", flags.explore);
    KB("helpEnabled", flags.help);
    KB("tipsEnabled", flags.tips);
    KB("tutorialEnabled", flags.tutorial);
    KB("ignoreInterrupts", flags.ignintr);
    KB("insuranceCheckpoint", flags.ins_chkpt);
    KB("constantInventoryLetters", flags.invlet_constant);
    KB("mentionDecor", flags.mention_decor);
    KB("mentionWalls", flags.mention_walls);
    KB("timedDelay", flags.nap);
    KB("pickupDropped", !flags.nopick_dropped);
    KB("pickup", flags.pickup);
    KB("pickupStolen", flags.pickup_stolen);
    KB("pickupThrown", flags.pickup_thrown);
    KB("pushOldWeapon", flags.pushweapon);
    KB("quickFarsight", flags.quick_farsight);
    KB("restOnSpace", flags.rest_on_space);
    KB("safePet", flags.safe_dog);
    KB("safeWait", flags.safe_wait);
    KB("commandAssistance", iflags.cmdassist);
    KB("fireAssist", iflags.fireassist);
    KB("autoDescribe", iflags.autodescribe);
    KB("statusUpdates", iflags.status_updates);
    KB("armorStatus", flags.armorstatus);
    KB("darkRoom", flags.dark_room);
    KB("goldUsesUnknownClass", flags.goldX);
    KB("implicitUncursed", flags.implicit_uncursed);
    KB("litCorridor", flags.lit_corridor);
    KB("showOwnScores", flags.end_own);
    KB("showExperience", flags.showexp);
    KB("showScore", flags.showscore);
    KB("showVersion", flags.showvers);
    KB("silentBell", flags.silent);
    KB("sortInventory", flags.sortpack);
    KB("sparkleEffects", flags.sparkle);
    KB("standoutMore", flags.standout);
    KB("terrainStatus", flags.terrainstatus);
    KB("showTime", flags.time);
    KB("tombstone", flags.tombstone);
    KB("verboseCombat", flags.verbose);
    KB("weaponStatus", flags.weaponstatus);
    KB("showHeroAsRace", flags.showrace);
    KB("travelCommandEnabled", flags.travelcmd);
    KB("fruitCreated", flags.made_fruit);
    KB("accessibleMessages", a11y.accessiblemsg);
    KB("combineMetaEscape", iflags.altmeta);
    KB("eightBitInput", iflags.wc_eight_bit_input);
    KB("extendedCommandMenu", iflags.extmenu);
    KB("inventorySelectionMenus", iflags.force_invmenu);
    KB("locationCommandMenu", iflags.herecmd_menu);
    KB("queryMenus", iflags.query_menu);
    KB("popupDialogs", iflags.wc_popup_dialog);
    KB("showDamageMessages", iflags.showdamage);
    KB("showPriceQuotes", iflags.pricequotes);
    KB("announceMonsterSpots", a11y.mon_notices);
    KB("announceMonsterMovement", a11y.mon_movement);
    KB("announceMapChanges", a11y.glyph_updates);
    K64("paranoidConfirmations", flags.paranoia_bits);
    K64("versionComponents", flags.versinfo);
    K64("autoUnlockActions", flags.autounlock);
    KI("pileLimit", flags.pile_limit);
    KI("scoreListTop", flags.end_top);
    KI("scoreListAround", flags.end_around);
    KI("messageHistoryLimit", iflags.msg_history);
    KS("pickupBurden", tbl(LSK_BURDEN, LSK_BURDEN_N, flags.pickup_burden));
    KS("vanquishedSort", LSK_VANQSORT[flags.vanq_sortmode]);
    KS("selectedPantheon", tbl(LSK_PANTHEON, LSK_PANTHEON_N, flags.pantheon));
    if (flags.suppress_alert)
        Sprintf(b, "%lu.%lu.%lu", (flags.suppress_alert >> 24) & 0xff,
                (flags.suppress_alert >> 16) & 0xff,
                (flags.suppress_alert >> 8) & 0xff);
    else
        b[0] = 0;
    KS("suppressAlertsBefore", b);
    KS("discoverySort", LSK_DISCOSORT[flags.discosort == 's' ? 1
                                     : flags.discosort == 'c' ? 2
                                     : flags.discosort == 'a' ? 3 : 0]);
    KS("lootSort", LSK_LOOTSORT[flags.sortloot == 'l' ? 1
                               : flags.sortloot == 'f' ? 2 : 0]);
    class_list("inventoryClassOrder", flags.inv_order);
    class_list("pickupClasses", flags.pickup_types);
    KS("menuStyle", tbl(LSK_MENUSTYLE, LSK_MENUSTYLE_N, flags.menu_style));
    KS("lootLetterStyle", LSK_LOOTABC[flags.lootabc ? 1 : 0]);
    KS("runDisplayMode", tbl(LSK_RUNMODE, LSK_RUNMODE_N, flags.runmode));
    KS("directionKeyLayout",
       !iflags.num_pad ? (gc.Cmd.swap_yz ? "vi with y-z swap" : "vi")
                       : layouts[1 + (iflags.num_pad_mode & 3)]);
    KS("menuInvertBehavior",
       iflags.menuinvertmode == 1 ? "skip protected rows when selecting"
       : iflags.menuinvertmode == 2 ? "never toggle protected rows"
       : "toggle every row");
    KS("previousMessageDisplay",
       iflags.prevmsg_window == 'c' ? "combination"
       : iflags.prevmsg_window == 'f' ? "full history"
       : iflags.prevmsg_window == 'r' ? "reversed history"
       : "single message");
    key("disclosurePolicy");
    obj_begin();
    KS("inventory", disclosure(flags.end_disclose[0]));
    KS("attributes", disclosure(flags.end_disclose[1]));
    KS("vanquished", disclosure(flags.end_disclose[2]));
    KS("genocided", disclosure(flags.end_disclose[3]));
    KS("conduct", disclosure(flags.end_disclose[4]));
    KS("overview", disclosure(flags.end_disclose[5]));
    obj_end();
    put_rule_lists();
    obj_end();
}

/* ---- RememberedGlyph (section 5.1, 8.2) --------------------------------- */

static const char *const wall_sets[] = { "main", "Mines", "Gehennom",
                                         "Fort Ludios", "Sokoban" };

static void
put_remembered_glyph(int glyph)
{
    obj_begin();
    if (glyph == NO_GLYPH || glyph_is_unexplored(glyph)) {
        KS("kind", "unexplored");
    } else if (glyph_is_nothing(glyph)) {
        KS("kind", "nothing");
    } else if (glyph_is_invisible(glyph)) {
        KS("kind", "invisible monster");
    } else if (glyph_is_warning(glyph)) {
        KS("kind", "warning");
        KI("level", glyph_to_warning(glyph));
    } else if (glyph_is_trap(glyph)) {
        KS("kind", "trap");
        KS("trap", tbl(LSK_TRAP, LSK_TRAP_N, glyph_to_trap(glyph)));
    } else if (glyph_is_cmap(glyph)) {
        int cmap = glyph_to_cmap(glyph);

        KS("kind", "terrain");
        KS("symbol", tbl(LSK_MAPSYM, LSK_MAPSYM_N, cmap));
        if (glyph >= GLYPH_CMAP_MAIN_OFF && glyph < GLYPH_CMAP_A_OFF)
            KS("wallSet", wall_sets[(glyph - GLYPH_CMAP_MAIN_OFF)
                                    / (S_trwall - S_vwall + 1)]);
        if (glyph_is_cmap_altar(glyph)) {
            static const char *const altars[] = {
                "unaligned", "chaotic", "neutral", "lawful", 0
            };
            const char *a = altars[glyph - GLYPH_ALTAR_OFF];

            if (a)
                KS("altarAlignment", a);
        }
    } else if (glyph_is_monster(glyph)) {
        int mndx = glyph_to_mon(glyph);

        KS("kind", "monster");
        KS("species", MONKEY(mndx));
        KS("gender", (glyph_is_normal_female_monster(glyph)
                      || glyph_is_female_pet(glyph)
                      || glyph_is_ridden_female_monster(glyph)
                      || glyph_is_detected_female_monster(glyph))
                         ? "female" : "male");
        KS("presentation", glyph_is_pet(glyph) ? "pet"
                           : glyph_is_ridden_monster(glyph) ? "ridden"
                           : glyph_is_detected_monster(glyph) ? "detected"
                           : "normal");
    } else if (glyph_is_body(glyph) || glyph_is_statue(glyph)
               || glyph_is_object(glyph)) {
        KS("kind", "object");
        KB("pileTop", glyph >= GLYPH_PILETOP_OFF && glyph < GLYPH_UNEXPLORED_OFF);
        key("detail");
        obj_begin();
        if (glyph_is_body(glyph)) {
            KS("kind", "corpse");
            KS("species", MONKEY(glyph_to_body_corpsenm(glyph)));
        } else if (glyph_is_statue(glyph)) {
            KS("kind", "statue");
            KS("species", MONKEY(glyph_to_statue_corpsenm(glyph)));
            KS("gender", (glyph_is_fem_statue(glyph)
                          || glyph_is_fem_statue_piletop(glyph))
                             ? "female" : "male");
        } else {
            int otyp = glyph_to_obj(glyph);

            if (glyph_is_generic_object(glyph)) {
                KS("kind", "object class");
                /* the generic object [n] stands for class n */
                KS("objectClass", tbl(LSK_OBJCLASS, LSK_OBJCLASS_N, otyp));
            } else if (!OBJ_NAME(objects[otyp])) {
                KS("kind", "appearance");
                KS("appearance", OBJKEY(otyp));
            } else {
                KS("kind", "object");
                KS("object", OBJKEY(otyp));
            }
        }
        obj_end();
    } else {
        KS("kind", "unexplored");
    }
    obj_end();
}

/* ---- ownership: which part a thing belongs to ---------------------------- */

static const char *cur_part;    /* the part being written: "global" or level */
static char level_part[32];      /* "level:<n>" of the level being written */
static boolean leaving;          /* it is a level the hero is leaving (or a
                                    restore is writing to its file) */
static long level_moves;         /* that level's last active move */

/* JSON text of members or elements, after any written before them */
static void
raw_list(const char *s)
{
    if (!s || !*s)
        return;
    if (need_comma[jdepth])
        raw(",");
    raw(s);
    need_comma[jdepth] = 1;
}

/* a reference to an entity owned by `part` */
static void
v_ref_in(const char *part, const char *kind, const char *prefix, long n)
{
    char b[128];

    if (!strcmp(part, cur_part))
        Sprintf(b, "#/entities/%s/%s:%ld", kind, prefix, n);
    else
        Sprintf(b, "%s#/entities/%s/%s:%ld", part, kind, prefix, n);
    obj_begin();
    key("$ref");
    v_str(b);
    obj_end();
}

static boolean on_level_chain(struct monst *);

/* the part that owns a monster: its level, or global while it migrates */
static const char *
monster_part(struct monst *m)
{
    return (m && on_level_chain(m)) ? level_part : "global";
}

static const char *
object_part(struct obj *o)
{
    while (o->where == OBJ_CONTAINED)
        o = o->ocontainer;
    switch (o->where) {
    case OBJ_FLOOR:
    case OBJ_BURIED:
        return level_part;
    case OBJ_MINVENT:
        return monster_part(o->ocarry);
    default:
        return "global";
    }
}

static void
v_objref(struct obj *o)
{
    if (!o)
        v_null();
    else
        v_ref_in(object_part(o), "objects", "object", o->o_id);
}

static void
v_monref(struct monst *m)
{
    if (!m)
        v_null();
    else
        v_ref_in(monster_part(m), "monsters", "monster", m->m_id);
}

/* the part that owns a light source: its target's (FIELDS.md 9.4); the
   hero's own light is global */
static const char *
light_part(light_source *ls)
{
    if (ls->type == LS_OBJECT)
        return object_part((struct obj *) ls->id.a_obj);
    if (ls->id.a_monst == &gy.youmonst)
        return "global";
    return monster_part((struct monst *) ls->id.a_monst);
}

/* ---- 7: objects --------------------------------------------------------- */

static void put_monster_record(struct monst *, boolean nested);

/* A dungeon's name.  A module's replacement branch keeps the internal name
   "Sokoban" (its dname shows the module's displayName, ext.c). */
static const char *
dungeon_name(int dnum)
{
    return (dnum == sokoban_dnum && ext_branch_active())
               ? "Sokoban" : svd.dungeons[dnum].dname;
}

static void
put_level_address(d_level *lev)
{
    obj_begin();
    key("levelId"), v_level(lev);
    KS("dungeon", dungeon_name(lev->dnum));
    KI("depth", depth(lev));
    KI("ledger", ledger_no(lev));
    obj_end();
}

/* the shopkeeper whose bill lists a used-up object (onbill() would call
   it a paid object on the bill) */
static struct monst *
billing_shopkeeper(struct obj *o)
{
    struct monst *shk;
    int i;

    for (shk = fmon; shk; shk = shk->nmon)
        if (shk->isshk && !DEADMONSTER(shk))
            for (i = 0; i < ESHK(shk)->billct; i++)
                if (ESHK(shk)->bill_p[i].bo_id == o->o_id)
                    return shk;
    return (struct monst *) 0;
}

static void
put_object_placement(struct obj *o)
{
    key("placement");
    obj_begin();
    switch (o->where) {
    case OBJ_FLOOR:
        KS("kind", "floor");
        KS("level", level_part);
        break;
    case OBJ_BURIED:
        KS("kind", "buried");
        KS("level", level_part);
        break;
    case OBJ_CONTAINED:
        KS("kind", "contained");
        key("container"), v_objref(o->ocontainer);
        break;
    case OBJ_INVENT:
        KS("kind", "hero-inventory");
        break;
    case OBJ_MINVENT:
        KS("kind", "monster-inventory");
        key("monster"), v_monref(o->ocarry);
        break;
    case OBJ_ONBILL:
        KS("kind", "shop-bill");
        key("shopkeeper"), v_monref(billing_shopkeeper(o));
        break;
    case OBJ_MIGRATING: {
        d_level to, from;
        long mask = o->owornmask;
        static const long traits[] = { M2_UNDEAD, M2_WERE, M2_HUMAN, M2_ELF,
                                       M2_DWARF, M2_GNOME, M2_ORC, M2_DEMON,
                                       M2_GIANT };
        int i;

        KS("kind", "migrating");
        to.dnum = o->ox, to.dlevel = o->oy;
        from.dnum = o->omigr_from_dnum, from.dlevel = o->omigr_from_dlevel;
        key("destination");
        if (to.dlevel > 0)
            put_level_address(&to);
        else
            v_null();
        key("migrationOrigin"), put_level_address(&from);
        KS("arrival", tbl(LSK_MIGR_ARRIVAL, LSK_MIGR_ARRIVAL_N,
                          (int) (mask & 0xff)));
        KB("doNotBreak", mask & MIGR_NOBREAK);
        KB("doNotScatter", mask & MIGR_NOSCATTER);
        KB("toSpecies", mask & MIGR_TO_SPECIES);
        KB("leftovers", mask & MIGR_LEFTOVERS);
        key("migrationTraits");
        arr_begin();
        if (mask & MIGR_TO_SPECIES)
            for (i = 0; i < SIZE(traits); i++)
                if (o->corpsenm & traits[i])
                    v_str(valkey(LSK_MIGR_TRAIT, traits[i]));
        arr_end();
        break;
    }
    case OBJ_DELETED:
        KS("kind", "deleted");
        break;
    default:
        KS("kind", "free");
    }
    obj_end();
}

/* unmodeledState.spe when nothing goes there (0 can: a candy bar's) */
#define NO_SPE LONG_MIN

/* an spe outside the typed field's range: the field reads as the range
   minimum and the raw value goes to unmodeledState.spe */
static int
spe_within(int spe, int lo, int hi, long *unmodeled_spe)
{
    if (spe >= lo && spe <= hi)
        return spe;
    *unmodeled_spe = spe;
    return lo;
}

/* the type-selected fields (section 7.1's stateKind table) */
static void
put_object_state(struct obj *o, long *unmodeled_spe)
{
    int otyp = o->otyp, kind = (otyp < NUM_OBJECTS) ? LSK_OBJDEF[otyp].state
                                                    : LSK_OBJDEF[ext_like_otyp(otyp)].state;
    int spe = o->spe;

    switch (kind) {
    case LSK_SK_ENCHANTMENT:
        KI("enchantment", spe);
        break;
    case LSK_SK_CHARGES:
        KI("charges", spe);
        break;
    case LSK_SK_CORPSE:
    case LSK_SK_FIGURINE:
    case LSK_SK_STATUE: {
        int g = spe & (CORPSTAT_GENDER);

        KS("species", MONKEY(o->corpsenm));
        KS("gender", g == CORPSTAT_MALE ? "male" : g == CORPSTAT_FEMALE
                     ? "female" : g == CORPSTAT_NEUTER ? "neuter"
                     : "unspecified");
        if (kind == LSK_SK_STATUE)
            KB("historic", spe & CORPSTAT_HISTORIC);
        break;
    }
    case LSK_SK_EGG:
        key("species");
        if (o->corpsenm == NON_PM)
            v_null();
        else
            v_str(MONKEY(o->corpsenm));
        spe = spe_within(spe, 0, 2, unmodeled_spe);
        KB("laidByHero", spe == 1);
        KB("royalJellyUpgraded", spe == 2);
        break;
    case LSK_SK_TIN:
        if (spe == 1) {
            KS("tinContents", "spinach");
        } else if (o->corpsenm == NON_PM) {
            KS("tinContents", "empty");
            if (spe)
                *unmodeled_spe = spe;
        } else {
            KS("tinContents", "monster");
            if (spe < 0 && -spe - 1 < LSK_TIN_PREP_N)
                KS("preparation", LSK_TIN_PREP[-spe - 1]);
            else if (spe > 0)
                *unmodeled_spe = spe;
        }
        key("species");
        if (o->corpsenm == NON_PM)
            v_null();
        else
            v_str(MONKEY(o->corpsenm));
        break;
    case LSK_SK_FRUIT:
        key("fruit"), v_id("fruit", spe);
        break;
    case LSK_SK_CANDY_WRAPPER:
        KS("wrapper", LSK_CANDY[spe_within(spe, 1, LSK_CANDY_N - 1,
                                           unmodeled_spe)]);
        break;
    case LSK_SK_TOWEL:
        KI("wetness", spe_within(spe, 0, 7, unmodeled_spe));
        break;
    case LSK_SK_CANDELABRUM:
        KI("attachedCandles", spe_within(spe, 0, 7, unmodeled_spe));
        break;
    case LSK_SK_MAGIC_LAMP:
        KB("djinniPresent", spe_within(spe, 0, 1, unmodeled_spe));
        break;
    case LSK_SK_SPECIAL_CONTAINER:
        spe = spe_within(spe, 0, 2, unmodeled_spe);
        KS("specialContents", spe == 1 ? "Schrodinger's cat"
                              : spe == 2 ? "royal coffers" : "ordinary");
        break;
    case LSK_SK_LEASH:
        key("leashedMonster");
        if (o->leashmon)
            v_ref_in(level_part, "monsters", "monster", o->leashmon);
        else
            v_null();
        break;
    case LSK_SK_POTION_ORIGIN:
        KB("fromSink", o->corpsenm == 1);
        break;
    case LSK_SK_SPELLBOOK_STUDY:
    case LSK_SK_NOVEL:
        if (kind == LSK_SK_NOVEL)
            KI("novelIndex", o->novelidx);
        if (o->spestudied) /* default 0, left out as the reference does */
            KI("studyCount", o->spestudied);
        if (spe)
            *unmodeled_spe = spe;
        break;
    case LSK_SK_SCARE_MONSTER_SCROLL:
        spe = spe_within(spe, 0, 1, unmodeled_spe);
        KS("pickupState", spe ? "picked up" : "untouched");
        break;
    case LSK_SK_MAIL_SCROLL:
        spe = spe_within(spe, 0, 2, unmodeled_spe);
        KS("provenance", spe == 1 ? "bones or wish" : spe == 2 ? "written"
                         : "normal");
        break;
    case LSK_SK_VENOM:
        KB("createdByHero", spe_within(spe, 0, 1, unmodeled_spe));
        break;
    case LSK_SK_LIGHT_ORIGIN:
        KB("transformedFromSpecialLight",
           spe_within(spe, 0, 1, unmodeled_spe) == 0);
        break;
    case LSK_SK_STACK_VARIANT:
        KI("stackVariant", spe_within(spe, 0, 7, unmodeled_spe));
        break;
    default:
        if (spe)
            *unmodeled_spe = spe;
        break;
    }
}

static void
put_object_record(struct obj *o)
{
    struct objdef_cond { unsigned char hazard, broken, recharge; } c;
    int like = o->otyp < NUM_OBJECTS ? o->otyp : ext_like_otyp(o->otyp);
    long unmodeled_spe = NO_SPE;
    char letter[2];
    struct obj *in;
    static const char *const losses[] = { "none", "other", "dropped",
                                          "stolen", "destroyed" };

    c.hazard = LSK_OBJDEF[like].hazard;
    c.broken = LSK_OBJDEF[like].broken;
    c.recharge = LSK_OBJDEF[like].recharge;
    obj_begin();
    key("id"), v_id("object", o->o_id);
    KS("type", OBJKEY(o->otyp));
    put_object_placement(o);
    if (o->where == OBJ_FLOOR || o->where == OBJ_BURIED)
        KC("position", o->ox, o->oy);
    else
        KN("position");
    K64("quantity", o->quan);
    KI("weight", o->owt);
    letter[0] = o->invlet, letter[1] = 0;
    KS("inventoryLetter", letter);
    key("artifact");
    if (o->oartifact)
        v_str(ls_artifact_key(o->oartifact));
    else
        v_null();
    K64("age", o->age);
    K64("wornMask", o->where == OBJ_MIGRATING ? 0 : o->owornmask);
    K64("propertiesMask", 0);
    KI("nutritionRemaining", o->oeaten);
    KI("timersAttached", o->timed);
    key("condition");
    obj_begin();
    KI("primaryDamage", o->oeroded);
    KI("secondaryDamage", o->oeroded2);
    KB("damageProof", o->oerodeproof);
    KI("rechargeCount", o->recharged);
    KB("onIce", o->otyp == CORPSE && o->recharged);
    KB("locked", c.broken == 1 && o->olocked);
    KB("broken", c.broken && o->obroken);
    KB("hazardActive", c.hazard && o->otrapped);
    obj_end();
    KB("blessed", o->blessed);
    KB("cursed", o->cursed);
    KB("knownExact", o->known);
    KB("knownDescription", o->dknown);
    KB("knownBuc", o->bknown);
    KB("knownErosionProof", o->rknown);
    KB("knownContents", o->cknown);
    KB("knownLock", o->lknown);
    KB("knownTrap", o->tknown);
    KB("unpaid", o->unpaid);
    KB("noCharge", o->no_charge);
    KB("lit", o->lamplit);
    KB("greased", o->greased);
    KB("globby", o->globby);
    KB("pickedUpPreviously", o->pickup_prev);
    KB("ghostly", o->ghostly);
    KS("lossReason", losses[o->how_lost <= 4 ? o->how_lost : 0]);
    KS("nameSource", !has_oname(o) ? "none" : o->oartifact ? "artifact"
                     : o->ghostly ? "bones" : "player");
    key("contents");
    arr_begin();
    for (in = o->cobj; in; in = in->nobj)
        v_id("object", in->o_id);
    arr_end();
    put_object_state(o, &unmodeled_spe);
    key("extra");
    obj_begin();
    KS("givenName", has_oname(o) ? ONAME(o) : (char *) 0);
    key("attachedMonster");
    if (has_omonst(o))
        put_monster_record(OMONST(o), TRUE);
    else
        v_null();
    key("associatedIdentity");
    if (has_omid(o) && OMID(o) && !o->globby)
        v_id("monster", OMID(o));
    else
        v_null();
    key("billingWeight");
    if (has_omid(o) && OMID(o) && o->globby)
        v_int(OMID(o));
    else
        v_null();
    obj_end();
    key("unmodeledState");
    obj_begin();
    if (unmodeled_spe != NO_SPE)
        KI("spe", unmodeled_spe);
    if (LSK_OBJDEF[like].state == LSK_SK_POTION_ORIGIN
        && o->fromsink != 0 && o->fromsink != 1)
        KI("corpsenm", o->corpsenm);
    if (o->otrapped && !c.hazard)
        KI("otrapped", 1);
    if (o->obroken && !c.broken)
        KI("obroken", 1);
    if (o->olocked && c.broken != 1)
        KI("olocked", 1);
    if (o->bypass)
        KI("bypass", 1);
    if (o->usecount && objects[like].oc_class != SPBOOK_CLASS)
        KI("usecount", o->usecount);
    obj_end();
    key("extensions");
    obj_begin();
    if (o->otyp == SADDLE && o->where != OBJ_MIGRATING
        && o->corpsenm != NON_PM) {
        /* corpsenm overloaded: the m_id of the steed that wore it */
        key("org.nethack.saddle-carrier-history");
        obj_begin();
        key("formerCarrier"), v_id("monster", o->corpsenm);
        obj_end();
    }
    obj_end();
    obj_end();
}

/* an object and everything inside it, into the current entities map */
static void
put_object_tree(struct obj *o)
{
    struct obj *in;
    char b[32];

    Sprintf(b, "object:%u", o->o_id);
    key(b);
    put_object_record(o);
    for (in = o->cobj; in; in = in->nobj)
        put_object_tree(in);
}

/* ---- 6: monsters -------------------------------------------------------- */

static boolean
on_level_chain(struct monst *m)
{
    struct monst *x;

    for (x = fmon; x; x = x->nmon)
        if (x == m)
            return TRUE;
    return FALSE;
}

static const char *
speed_key(int s)
{
    return s == MSLOW ? "slowed" : s == MFAST ? "fast" : "normal";
}

/* MonsterAppearance from m_ap_type / mappearance / mcorpsenm */
static void
put_appearance(int ap_type, unsigned appearance, int corpsenm, boolean dknown)
{
    obj_begin();
    switch (ap_type) {
    case M_AP_FURNITURE:
        KS("kind", "map feature");
        KS("value", tbl(LSK_MAPSYM, LSK_MAPSYM_N, (int) appearance));
        if (appearance == S_altar)
            KS("altarAlignment", alignment_key(Amask2align(corpsenm)));
        break;
    case M_AP_OBJECT:
        KS("kind", "object");
        KS("value", OBJKEY((int) appearance));
        if (appearance == CORPSE || appearance == STATUE
            || appearance == FIGURINE || appearance == EGG
            || appearance == TIN) {
            key("objectSpecies");
            if (corpsenm != NON_PM)
                v_str(MONKEY(corpsenm));
            else
                v_null();
        } else if (appearance == SLIME_MOLD) {
            key("fruit"), v_id("fruit", corpsenm);
        }
        break;
    case M_AP_MONSTER:
        KS("kind", "monster");
        KS("value", MONKEY((int) appearance));
        break;
    default:
        KS("kind", "self");
        KN("value");
    }
    KB("descriptionKnown", dknown);
    obj_end();
}

static void
put_monster_extra(struct monst *m)
{
    char parent[32];

    Sprintf(parent, "monster:%u", m->m_id);
    key("extra");
    obj_begin();
    KS("givenName", has_mgivenname(m) ? MGIVENNAME(m) : (char *) 0);
    key("pet");
    if (has_edog(m)) {
        struct edog *e = EDOG(m);

        obj_begin();
        KS("parentMonster", parent);
        K64("lastDropMove", e->droptime);
        KI("lastDropDistance", e->dropdist);
        KI("apport", e->apport);
        K64("lastWhistleMove", e->whistletime);
        K64("hungryAtMove", e->hungrytime);
        KC("previousGoal", e->ogoal.x, e->ogoal.y);
        KI("abuse", e->abuse);
        KI("revivals", e->revivals);
        KI("maximumHpPenalty", e->mhpmax_penalty);
        KB("heroTriedToKill", e->killed_by_u);
        obj_end();
    } else {
        v_null();
    }
    key("minion");
    if (has_emin(m)) {
        obj_begin();
        KS("parentMonster", parent);
        KS("alignment", alignment_key(EMIN(m)->min_align));
        KB("renegade", EMIN(m)->renegade);
        obj_end();
    } else {
        v_null();
    }
    key("priest");
    if (has_epri(m)) {
        struct epri *e = EPRI(m);

        obj_begin();
        KS("parentMonster", parent);
        KS("shrineAlignment", alignment_key(e->shralign));
        key("shrineRoom"), v_id("room", e->shroom - ROOMOFFSET);
        KC("shrinePosition", e->shrpos.x, e->shrpos.y);
        key("shrineLevel"), v_level(&e->shrlevel);
        KI("cheapskateCount", e->cheapskate_count);
        K64("lastIntoneMove", e->intone_time);
        K64("lastEnterMove", e->enter_time);
        K64("lastHostileMove", e->hostile_time);
        K64("lastPeacefulMove", e->peaceful_time);
        obj_end();
    } else {
        v_null();
    }
    key("shopkeeper");
    if (has_eshk(m)) {
        struct eshk *e = ESHK(m);
        int i;

        obj_begin();
        KS("parentMonster", parent);
        K64("robbed", e->robbed);
        K64("credit", e->credit);
        K64("debit", e->debit);
        K64("loan", e->loan);
        KS("shopType", tbl(LSK_ROOMTYPE, LSK_ROOMTYPE_N, e->shoptype));
        key("shopRoom"), v_id("room", e->shoproom - ROOMOFFSET);
        KB("following", e->following);
        KB("surcharge", e->surcharge);
        KB("dismissKops", e->dismiss_kops);
        KC("homePosition", e->shk.x, e->shk.y);
        KC("doorPosition", e->shd.x, e->shd.y);
        key("shopLevel"), v_level(&e->shoplevel);
        key("bill");
        arr_begin();
        for (i = 0; i < e->billct; i++) {
            obj_begin();
            key("objectId"), v_id("object", e->bill[i].bo_id);
            KB("usedUp", e->bill[i].useup);
            K64("unitPrice", e->bill[i].price);
            K64("usedQuantity", e->bill[i].bquan);
            obj_end();
        }
        arr_end();
        KB("occupancyRecheckPending", e->bill_p == (struct bill_x *) -1000);
        KI("breakSequence", e->break_seq);
        KB("sequenceWasPeaceful", e->seq_peaceful);
        KI("visitCount", e->visitct);
        KS("customerName", e->customer);
        KS("shopkeeperName", e->shknam);
        obj_end();
    } else {
        v_null();
    }
    key("vaultGuard");
    if (has_egd(m)) {
        struct egd *e = EGD(m);
        int i;

        obj_begin();
        KS("parentMonster", parent);
        KI("restoreCursor", e->fcbeg);
        KI("constructedLength", e->fcend);
        key("vaultRoom"), v_id("room", e->vroom);
        KC("goal", e->gdx, e->gdy);
        KC("previousPosition", e->ogx, e->ogy);
        key("homeLevel"), v_level(&e->gdlevel);
        KI("warningCount", e->warncnt);
        KI("dropGoldDemandCount", e->dropgoldcnt);
        KB("released", e->gddone);
        K64("witnessFlags", e->witness);
        key("fakeCorridor");
        arr_begin();
        for (i = 0; i < e->fcend; i++) {
            obj_begin();
            KC("position", e->fakecorr[i].fx, e->fakecorr[i].fy);
            key("state");
            put_terrain_flag_state(e->fakecorr[i].ftyp, e->fakecorr[i].flags);
            obj_end();
        }
        arr_end();
        obj_end();
    } else {
        v_null();
    }
    key("bones");
    if (has_ebones(m)) {
        struct ebones *e = EBONES(m);

        obj_begin();
        KS("parentMonster", parent);
        KS("role", tbl(LSK_ROLE, LSK_ROLE_N, e->role));
        KS("race", tbl(LSK_RACE, LSK_RACE_N, e->race));
        key("oldAlignment");
        obj_begin();
        KS("type", alignment_key(e->oldalign.type));
        KI("record", e->oldalign.record);
        KI("abuse", e->oldalign.abuse);
        obj_end();
        KI("experienceLevelAtDeath", e->deathlevel);
        KI("luck", e->luck);
        KS("species", MONKEY(e->mnum));
        KB("female", e->female);
        KB("demigod", e->demigod);
        KB("crowned", e->crowned);
        obj_end();
    } else {
        v_null();
    }
    obj_end();
}

static void
put_monster_record(struct monst *m, boolean nested)
{
    long st = m->mstate;
    const char *placement;
    boolean migr;
    int i;
    struct obj *o;

    if (st & MON_DETACH)
        placement = "detached";
    else if (DEADMONSTER(m) && !nested)
        placement = "deleted";
    else if ((st & MON_LIMBO) && (st & MON_MIGRATING))
        placement = "limbo";
    else if (st & MON_MIGRATING)
        placement = "migrating";
    else if (st & MON_ENDGAME_FREE)
        placement = "following";
    else
        placement = "floor";
    migr = !strcmp(placement, "migrating") || !strcmp(placement, "limbo");

    obj_begin();
    key("id"), v_id("monster", m->m_id);
    KS("species", MONKEY(m->data ? monsndx(m->data) : m->mnum));
    key("originalShapechangerSpecies");
    if (m->cham >= LOW_PM)
        v_str(MONKEY(m->cham));
    else
        v_null();
    KS("placement", placement);
    if (m->mx || m->my)
        KC("position", m->mx, m->my);
    else
        KN("position");
    if (migr)
        KC("believedHeroPosition", 0, 0);
    else
        KC("believedHeroPosition", m->mux, m->muy);
    key("track");
    arr_begin();
    if (!migr)
        for (i = 0; i < MTSZ; i++)
            v_coord(m->mtrack[i].x, m->mtrack[i].y);
    arr_end();
    KC("goal", m->mgoal.x, m->mgoal.y);
    KI("hitPoints", m->mhp);
    KI("maximumHitPoints", m->mhpmax);
    KI("level", m->m_lev);
    KI("alignmentValue", m->malign);
    KI("movement", m->movement);
    KS("speed", speed_key(m->mspeed));
    KS("intrinsicSpeed", speed_key(m->permspeed));
    K64("lastMove", m->mlstmv);
    KI("specialCooldown", m->mspec_used);
    KI("eatingTurns", m->meating);
    KI("tameness", m->mtame);
    KI("fleeTurns", m->mfleetim);
    KI("blindTurns", m->mblinded);
    KI("frozenTurns", m->mfrozen);
    K64("strategy", (unsigned long) m->mstrategy);
    K64("trapKnowledge", m->mtrapseen);
    key("transitState");
    obj_begin();
    KB("bubbleMoving", st & MON_BUBBLEMOVE);
    KB("endgameFree", st & MON_ENDGAME_FREE);
    KB("endgameMigrating", st & MON_ENDGAME_MIGR);
    KB("obliterate", st & MON_OBLITERATE);
    KB("stillArriving", st & MON_STILL_ARRIVING);
    obj_end();
    if (migr) {
        d_level to, from;

        to.dnum = m->mux, to.dlevel = m->muy;
        from.dnum = m->mtrack[2].x, from.dlevel = m->mtrack[2].y;
        key("destinationLevel"), v_level(&to);
        KS("arrivalMode", tbl(LSK_MIGR_ARRIVAL, LSK_MIGR_ARRIVAL_N,
                              m->mtrack[0].x));
        KC("preferredPosition", m->mtrack[1].x, m->mtrack[1].y);
        key("originLevel"), put_level_address(&from);
        KB("arrivingFromDeeperLevel", m->mtrack[0].y & 1);
        KB("originWasWizardTower", m->mtrack[0].y & 2);
    }
    KB("speciesLeftovers", m->migflags & MIGR_LEFTOVERS);
    K64("intrinsicResistances", m->mintrinsics);
    K64("extrinsicResistances", m->mextrinsics);
    K64("observedHeroResistances", m->seen_resistance);
    key("statuses");
    obj_begin();
    KB("female", m->female);
    KB("invisible", m->minvis);
    KB("invisibilityBlocked", m->invis_blkd);
    KB("intrinsicallyInvisible", m->perminvis);
    KB("cancelled", m->mcan);
    KB("buried", m->mburied);
    KB("undetected", m->mundetected);
    KB("canSee", m->mcansee);
    KB("revived", m->mrevived);
    KB("cloned", m->mcloned);
    KB("vengeful", m->mavenge);
    KB("fleeing", m->mflee);
    KB("sleeping", m->msleeping);
    KB("stunned", m->mstun);
    KB("canMove", m->mcanmove);
    KB("confused", m->mconf);
    KB("peaceful", m->mpeaceful);
    KB("trapped", m->mtrapped);
    KB("leashed", m->mleashed);
    KB("shopkeeper", m->isshk);
    KB("minion", m->isminion);
    KB("vaultGuard", m->isgd);
    KB("priest", m->ispriest);
    KB("wizard", m->iswiz);
    KB("temporarilyLit", m->mtemplit);
    KB("everSeen", m->meverseen);
    KB("currentlySpotted", m->mspotted);
    KB("wandExperienced", m->mwandexp);
    KB("generatedWithLevel", m->mgenmklev);
    obj_end();
    key("appearance");
    put_appearance(M_AP_TYPE(m), m->mappearance,
                   has_mcorpsenm(m) ? MCORPSENM(m) : NON_PM,
                   (m->m_ap_type & M_AP_F_DKNOWN) != 0);
    key("inventory");
    arr_begin();
    for (o = m->minvent; o; o = o->nobj)
        v_id("object", o->o_id);
    arr_end();
    key("wielded"), v_objref(m->mw);
    K64("wornMask", m->misc_worn_check & ~I_SPECIAL);
    KB("gearRecheckPending", m->misc_worn_check & I_SPECIAL);
    KS("weaponPreference", tbl(LSK_WEAPONCHECK, LSK_WEAPONCHECK_N,
                               m->weapon_check));
    key("wormState");
    obj_begin();
    if (!m->wormno) {
        KS("kind", "none");
    } else if (migr || !strcmp(placement, "detached")) {
        KS("kind", "detached segments");
        KI("segmentCount", m->wormno);
    } else {
        KS("kind", "level worm");
        key("wormId"), v_id("worm", m->wormno);
    }
    obj_end();
    put_monster_extra(m);
    key("extensions"), obj_begin(), obj_end();
    key("unmodeledState");
    obj_begin();
    if (st & ~(MON_DETACH | MON_MIGRATING | MON_LIMBO
               | MON_ENDGAME_FREE | MON_ENDGAME_MIGR | MON_OBLITERATE
               | MON_BUBBLEMOVE | MON_STILL_ARRIVING))
        KI("mstate", st);
    obj_end();
    obj_end();
}

/* a monster and its inventory's objects (the latter into `objects`) */
static void
put_monster_entry(struct monst *m)
{
    char b[32];

    Sprintf(b, "monster:%u", m->m_id);
    key(b);
    put_monster_record(m, FALSE);
}

/* ---- 5: the hero -------------------------------------------------------- */

static const char *const attr_names[] = { "strength", "intelligence",
                                          "wisdom", "dexterity",
                                          "constitution", "charisma" };

static void
put_attribute_set(const char *k, struct attribs *a)
{
    int i;

    key(k);
    obj_begin();
    for (i = 0; i < A_MAX; i++)
        KI(attr_names[i], a->a[i]);
    obj_end();
}

static void
room_list(const char *k, const char *rooms)
{
    key(k);
    arr_begin();
    for (; *rooms; rooms++)
        v_id("room", *rooms - ROOMOFFSET);
    arr_end();
}

static void
put_hero_record(void)
{
    int i;
    struct obj *o;
    static const char *const trap_kinds[] = { "none", "bear trap", "pit",
                                              "web", "lava",
                                              "embedded in floor",
                                              "buried ball" }; /* TT_* */

    obj_begin();
    KC("position", u.ux, u.uy);
    KC("previousPosition", u.ux0, u.uy0);
    key("direction");
    obj_begin();
    KI("dx", u.dx), KI("dy", u.dy), KI("dz", u.dz);
    obj_end();
    if (svc.context.travel)
        KC("travelTarget", u.tx, u.ty);
    else
        KN("travelTarget");
    key("level"), v_level(&u.uz);
    key("previousLevel"), v_level(&u.uz0);
    key("destinationLevel");
    if (u.utotype)
        v_level(&u.utolev);
    else
        v_null();
    key("destinationType");
    obj_begin();
    KS("mechanism", (u.utotype & UTOTYPE_PORTAL) ? "portal"
                    : (u.utotype & UTOTYPE_FALLING) ? "falling"
                    : (u.utotype & UTOTYPE_ATSTAIRS) ? "stairs" : "ordinary");
    KB("removePortal", u.utotype & UTOTYPE_RMPORTAL);
    KB("deferred", u.utotype & UTOTYPE_DEFERRED);
    obj_end();
    key("cameFromLevel"), v_level(&u.ucamefrom);
    KB("moved", u.umoved);
    KI("corridorTurnBias", u.last_str_turn);
    KI("movementPoints", u.umovement);
    key("experience");
    obj_begin();
    KI("currentLevel", u.ulevel);
    KI("highestRecoverableLevel", u.ulevelmax);
    KI("highestLevelEver", u.ulevelpeak);
    K64("experiencePoints", u.uexp);
    K64("scoreExperience", u.urexp);
    key("levelHpGains");
    arr_begin();
    for (i = 0; i < MAXULEV; i++)
        v_int(u.uhpinc[i]);
    arr_end();
    key("levelEnergyGains");
    arr_begin();
    for (i = 0; i < MAXULEV; i++)
        v_int(u.ueninc[i]);
    arr_end();
    obj_end();
    key("health");
    obj_begin();
    KI("current", u.uhp), KI("maximum", u.uhpmax), KI("peakMaximum", u.uhppeak);
    obj_end();
    key("energy");
    obj_begin();
    KI("current", u.uen), KI("maximum", u.uenmax), KI("peakMaximum", u.uenpeak);
    obj_end();
    key("polymorph");
    obj_begin();
    KS("baseSpecies", MONKEY(u.umonster));
    KS("currentSpecies", MONKEY(u.umonnum));
    key("chameleonBaseSpecies");
    if (u.mcham >= LOW_PM)
        v_str(MONKEY(u.mcham));
    else
        v_null();
    KI("currentHp", u.mh);
    KI("maximumHp", u.mhmax);
    KI("remainingTurns", u.mtimedone);
    put_attribute_set("savedHumanCurrentAttributes", &u.macurr);
    put_attribute_set("savedHumanMaximumAttributes", &u.mamax);
    KS("savedHumanGender", gender_key(u.mfemale));
    key("appearance");
    put_appearance(M_AP_TYPE(&gy.youmonst), gy.youmonst.mappearance,
                   NON_PM, (gy.youmonst.m_ap_type & M_AP_F_DKNOWN) != 0);
    obj_end();
    key("attributes");
    obj_begin();
    for (i = 0; i < A_MAX; i++) {
        key(attr_names[i]);
        obj_begin();
        KI("current", u.acurr.a[i]);
        KI("maximum", u.amax.a[i]);
        KI("bonus", u.abon.a[i]);
        KI("exercise", u.aexe.a[i]);
        KI("temporary", u.atemp.a[i]);
        KI("temporaryTimeout", u.atime.a[i]);
        obj_end();
    }
    obj_end();
    key("properties");
    obj_begin();
    for (i = 1; i <= LAST_PROP; i++) {
        key(tbl(LSK_PROPERTY, LSK_PROPERTY_N, i));
        obj_begin();
        K64("intrinsic", u.uprops[i].intrinsic);
        K64("extrinsic", u.uprops[i].extrinsic);
        K64("blocked", u.uprops[i].blocked);
        obj_end();
    }
    obj_end();
    key("visionRanges");
    obj_begin();
    KI("night", u.nv_range);
    KI("xray", u.xray_range);
    KI("unblindTelepathy", u.unblind_telepat_range);
    obj_end();
    key("hunger");
    obj_begin();
    KI("nutrition", u.uhunger);
    KS("category", hunger_key(u.uhs));
    obj_end();
    key("alignment");
    obj_begin();
    KS("type", alignment_key(u.ualign.type));
    KI("record", u.ualign.record);
    KI("abuse", u.ualign.abuse);
    KS("baseOriginal", alignment_key(u.ualignbase[A_ORIGINAL]));
    KS("baseCurrent", alignment_key(u.ualignbase[A_CURRENT]));
    obj_end();
    key("luck");
    obj_begin();
    KI("base", u.uluck), KI("carriedBonus", u.moreluck);
    obj_end();
    key("combatBonuses");
    obj_begin();
    KI("toHit", u.uhitinc);
    KI("damage", u.udaminc);
    KI("armorClass", u.uac);
    KI("spellProtection", u.uspellprot);
    KI("spellProtectionRemaining", u.usptime);
    KI("spellProtectionInterval", u.uspmtime);
    obj_end();
    key("prayer");
    obj_begin();
    KI("godAnger", u.ugangr);
    KI("artifactGifts", u.ugifts);
    KI("blessing", u.ublessed);
    KI("blessingCooldown", u.ublesscnt);
    KB("invulnerable", u.uinvulnerable);
    KI("demigodTurns", u.udg_cnt);
    obj_end();
    key("rooms");
    obj_begin();
    room_list("currentRooms", u.urooms);
    room_list("previousRooms", u.urooms0);
    room_list("enteredRooms", u.uentered);
    room_list("currentShops", u.ushops);
    room_list("previousShops", u.ushops0);
    room_list("enteredShops", u.ushops_entered);
    room_list("leftShops", u.ushops_left);
    obj_end();
    key("trap");
    obj_begin();
    KS("kind", u.utrap && u.utraptype < SIZE(trap_kinds)
                   ? trap_kinds[u.utraptype] : "none");
    KI("remainingTurns", u.utrap);
    obj_end();
    key("swallowing");
    obj_begin();
    KB("active", u.uswallow);
    KI("swallowedTurns", u.uswldtim);
    key("stuckTo"), v_monref(u.ustuck);
    obj_end();
    key("riding");
    obj_begin();
    key("steed"), v_monref(u.usteed);
    KI("gallopTurns", u.ugallop);
    K64("totalRidingTurns", u.urideturns);
    obj_end();
    key("punishment");
    obj_begin();
    key("ball"), v_objref(uball);
    key("chain"), v_objref(uchain);
    KI("feltMask", u.bc_felt);
    key("displayOrder");
    arr_begin();
    if (uball && uchain && uball->where == OBJ_FLOOR
        && uchain->where == OBJ_FLOOR && uball->ox == uchain->ox
        && uball->oy == uchain->oy) {
        struct obj *o = svl.level.objects[uball->ox][uball->oy];

        /* bottom-up, from the pile itself (u.bc_order is kept current
           only while the hero is blind) */
        while (o && o != uball && o != uchain)
            o = o->nexthere;
        if (o == uchain) /* the chain is above the ball */
            v_str("ball"), v_str("chain");
        else
            v_str("chain"), v_str("ball");
    }
    arr_end();
    /* never punished, the C still has its zeroed start; the reference
       writes that as unexplored (NO_GLYPH) */
    key("ballUnderlyingGlyph"), put_remembered_glyph(u.bglyph ? u.bglyph : NO_GLYPH);
    key("chainUnderlyingGlyph"), put_remembered_glyph(u.cglyph ? u.cglyph : NO_GLYPH);
    obj_end();
    key("equipment");
    obj_begin();
    key("primaryWeapon"), v_objref(uwep);
    key("secondaryWeapon"), v_objref(uswapwep);
    key("quiver"), v_objref(uquiver);
    key("armor"), v_objref(uarm);
    key("cloak"), v_objref(uarmc);
    key("helmet"), v_objref(uarmh);
    key("shield"), v_objref(uarms);
    key("gloves"), v_objref(uarmg);
    key("boots"), v_objref(uarmf);
    key("shirt"), v_objref(uarmu);
    key("amulet"), v_objref(uamul);
    key("leftRing"), v_objref(uleft);
    key("rightRing"), v_objref(uright);
    key("facewear"), v_objref(ublindf);
    key("skin"), v_objref(uskin);   /* dragon scales grown into */
    KB("showBashingReminder", gu.unweapon);
    obj_end();
    key("inventory");
    arr_begin();
    for (o = gi.invent; o; o = o->nobj)
        v_id("object", o->o_id);
    arr_end();
    key("skills");
    obj_begin();
    KI("slots", u.weapon_slots);
    KI("advances", u.skills_advanced);
    key("advancementHistory");
    arr_begin();
    for (i = 0; i < u.skills_advanced; i++)
        v_str(tbl(LSK_SKILL, LSK_SKILL_N, u.skill_record[i]));
    arr_end();
    key("skills");
    obj_begin();
    for (i = 0; i < P_NUM_SKILLS; i++) {
        key(tbl(LSK_SKILL, LSK_SKILL_N, i));
        obj_begin();
        KI("current", u.weapon_skills[i].skill);
        KI("maximum", u.weapon_skills[i].max_skill);
        KI("advance", u.weapon_skills[i].advance);
        obj_end();
    }
    obj_end();
    KB("twoWeaponing", u.twoweap);
    obj_end();
    key("spells");
    arr_begin();
    for (i = 0; i < MAXSPELL && svs.spl_book[i].sp_id != NO_SPELL; i++) {
        obj_begin();
        KS("spell", OBJKEY(svs.spl_book[i].sp_id));
        KI("level", svs.spl_book[i].sp_lev);
        KI("knowledge", svs.spl_book[i].sp_know);
        obj_end();
    }
    arr_end();
    key("conduct");
    obj_begin();
    KI("animalFood", u.uconduct.unvegetarian);
    KI("animalProduct", u.uconduct.unvegan);
    KI("food", u.uconduct.food);
    KI("gnostic", u.uconduct.gnostic);
    KI("weaponHits", u.uconduct.weaphit);
    KI("kills", u.uconduct.killer);
    KI("literate", u.uconduct.literate);
    KI("objectPolymorphs", u.uconduct.polypiles);
    KI("selfPolymorphs", u.uconduct.polyselfs);
    KI("wishes", u.uconduct.wishes);
    KI("artifactWishes", u.uconduct.wisharti);
    KI("historicElbereth", u.uconduct.hf_reserved1);
    KI("sokobanCheats", u.uconduct.sokocheat);
    KI("petsObtained", u.uconduct.pets);
    KI("reserved1", u.uconduct.reserved1);
    KI("reserved2", u.uconduct.reserved2);
    KI("reserved3", u.uconduct.reserved3);
    KI("reserved4", u.uconduct.reserved4);
    obj_end();
    key("roleplay");
    obj_begin();
    KB("blind", u.uroleplay.blind);
    KB("nudist", u.uroleplay.nudist);
    KB("deaf", u.uroleplay.deaf);
    KB("pauper", u.uroleplay.pauper);
    KB("rerollEnabled", u.uroleplay.reroll);
    KI("bonesFilesLoaded", u.uroleplay.numbones);
    KI("rerollsUsed", u.uroleplay.numrerolls);
    obj_end();
    key("events");
    obj_begin();
    KB("minorOracle", u.uevent.minor_oracle);
    KB("majorOracle", u.uevent.major_oracle);
    KB("readTribute", u.uevent.read_tribute);
    KB("questCalled", u.uevent.qcalled);
    KB("questExpelled", u.uevent.qexpelled);
    KB("questCompleted", u.uevent.qcompleted);
    KI("castleTuneKnowledge", u.uevent.uheard_tune);
    KB("openedCastleDrawbridge", u.uevent.uopened_dbridge);
    KB("invoked", u.uevent.invoked);
    KB("enteredGehennom", u.uevent.gehennom_entered);
    KI("handOfElbereth", u.uevent.uhand_of_elbereth);
    KB("demigod", u.uevent.udemigod);
    KB("vibratingSquare", u.uevent.uvibrated);
    KB("ascended", u.uevent.ascended);
    KB("amuletWish", u.uevent.amulet_wish);
    obj_end();
    key("possessions");
    obj_begin();
    KB("amulet", u.uhave.amulet);
    KB("bell", u.uhave.bell);
    KB("book", u.uhave.book);
    KB("candelabrum", u.uhave.menorah);
    KB("questArtifact", u.uhave.questart);
    obj_end();
    key("achievements");
    arr_begin();
    for (i = 0; u.uachieved[i]; i++) {
        int a = u.uachieved[i];

        obj_begin();
        KS("achievement", tbl(LSK_ACHIEVEMENT, LSK_ACHIEVEMENT_N, abs(a)));
        key("gender");
        if (a >= ACH_RNK1 && a <= ACH_RNK8)
            v_str(gender_key(a < 0));
        else if (-a >= ACH_RNK1 && -a <= ACH_RNK8)
            v_str("female");
        else
            v_null();
        obj_end();
    }
    arr_end();
    KI("mortality", u.umortality);
    key("graveAriseSpecies");
    if (u.ugrave_arise >= LOW_PM)
        v_str(MONKEY(u.ugrave_arise));
    else
        v_null();
    K64("moneyAtStart", u.umoney0);
    KI("vaultTurns", u.uinvault);
    K64("sleepStartMove", u.usleep);
    key("lycanthropeSpecies");
    if (u.ulycn >= LOW_PM)
        v_str(MONKEY(u.ulycn));
    else
        v_null();
    key("sicknessKinds");
    arr_begin();
    if (u.usick_type & SICK_VOMITABLE)
        v_str("food poisoning");
    if (u.usick_type & SICK_NONVOMITABLE)
        v_str("illness");
    arr_end();
    KI("confuseMonsterCharges", u.umconf);
    KI("creamBlindnessTurns", u.ucreamed);
    KB("inWater", u.uinwater);
    KB("canSenseUnsafeFood", u.uedibility);
    K64("lastCleansedMove", u.ucleansed);
    KB("buried", u.uburied);
    KB("undetected", u.uundetected);
    KS("handedness", u.uhandedness ? "left-handed" : "right-handed");
    key("extensions"), obj_begin(), obj_end();
    obj_end();
}

/* ---- 8.2 / 9.8: terrain and its five flag bits -------------------------- */

/* One square's semantic terrain facts (MapColumns, TerrainFlagState). */
struct cell {
    const char *terrain, *orientation, *doorState, *dbDir, *dbSub,
        *ladder, *ice, *altar, *roomSearch;
    int wallMode, residue, room;          /* wallMode/room -1: null */
    boolean nonDig, nonPass, doorTrapped, sinkPudding, sinkDishwasher,
        sinkRing, treeLooted, treeSwarm, throneLooted, fountainLooted,
        fountainWarned, fountainBlessed, graveEmpty, graveDisturbed,
        altarShrine, altarSanctum, digDown, arborealSdoor, lit, wasLit,
        roomEdge;
    int seenv;
};

static boolean
is_wall_typ(int typ)
{
    return (typ >= VWALL && typ <= DBWALL);
}

static void
project_flags(int typ, int fl, int horizontal, struct cell *c)
{
    int named = 0;

    (void) memset(c, 0, sizeof *c);
    c->wallMode = -1;
    c->room = -1;
    c->terrain = tbl(LSK_TERRAIN, LSK_TERRAIN_N, typ);
    if (is_wall_typ(typ)) {
        c->wallMode = fl & WM_MASK;
        c->nonDig = (fl & W_NONDIGGABLE) != 0;
        c->nonPass = (fl & W_NONPASSWALL) != 0;
        named = 0x1f;
    } else if (typ == SDOOR) {
        c->wallMode = fl & WM_MASK;
        c->doorState = (fl & D_LOCKED) ? "locked" : 0;
        c->doorTrapped = (fl & D_TRAPPED) != 0;
        named = 0x1f;
    } else if (typ == DOOR) {
        int d = fl & ~D_TRAPPED;

        c->doorState = d == D_NODOOR ? "doorway" : (d & D_BROKEN) ? "broken"
                       : (d & D_ISOPEN) ? "open" : (d & D_LOCKED) ? "locked"
                       : "closed";
        c->doorTrapped = (fl & D_TRAPPED) != 0;
        named = 0x1f;
    } else if (typ == DRAWBRIDGE_UP || typ == DRAWBRIDGE_DOWN) {
        c->dbDir = tbl(LSK_DB_DIR, LSK_DB_DIR_N, fl & DB_DIR);
        c->dbSub = valkey(LSK_DB_SUBSTRATE, fl & DB_UNDER);
        named = 0x1f;
    } else if (typ == ALTAR) {
        c->altar = alignment_key(Amask2align(fl & AM_MASK));
        c->altarShrine = (fl & AM_SHRINE) != 0;
        c->altarSanctum = (fl & AM_SANCTUM) != 0;
        named = 0x1f;
    } else if (typ == STONE || typ == IRONBARS) {
        c->nonDig = (fl & W_NONDIGGABLE) != 0;
        c->nonPass = (fl & W_NONPASSWALL) != 0;
        named = W_NONDIGGABLE | W_NONPASSWALL;
    } else if (typ == TREE) {
        c->treeLooted = (fl & TREE_LOOTED) != 0;
        c->treeSwarm = (fl & TREE_SWARM) != 0;
        c->nonDig = (fl & W_NONDIGGABLE) != 0;
        c->nonPass = (fl & W_NONPASSWALL) != 0;
        named = 1 | 2 | 8 | 16;
    } else if (typ == SINK) {
        c->sinkPudding = (fl & S_LPUDDING) != 0;
        c->sinkDishwasher = (fl & S_LDWASHER) != 0;
        c->sinkRing = (fl & S_LRING) != 0;
        named = 7;
    } else if (typ == FOUNTAIN) {
        c->fountainLooted = (fl & F_LOOTED) != 0;
        c->fountainWarned = (fl & F_WARNED) != 0;
        named = 3;
    } else if (typ == LADDER) {
        c->ladder = valkey(LSK_LADDER, fl & 3);
        named = 3;
    } else if (typ == ICE) {
        c->ice = valkey(LSK_ICE, fl & (ICED_POOL | ICED_MOAT));
        named = ICED_POOL | ICED_MOAT;
    } else if (typ == THRONE) {
        c->throneLooted = (fl & T_LOOTED) != 0;
        named = 1;
    } else if (typ == GRAVE) {
        c->graveEmpty = (fl & 1) != 0;
        named = 1;
    }
    c->residue = fl & ~named;
    if (is_wall_typ(typ) || typ == DOOR || typ == SDOOR || typ == IRONBARS
        || typ == DRAWBRIDGE_UP || typ == DRAWBRIDGE_DOWN)
        c->orientation = horizontal ? "horizontal" : "vertical";
    else if (typ == FOUNTAIN)
        c->fountainBlessed = horizontal;
    else if (typ == GRAVE)
        c->graveDisturbed = horizontal;
    else
        c->orientation = horizontal ? "horizontal" : 0;
}

/* the flag fields of a TerrainFlagState (shop damage, fake corridors) */
static void
put_flag_fields(struct cell *c)
{
    if (c->wallMode >= 0)
        KI("wallMode", c->wallMode);
    KB("wallNonDiggable", c->nonDig);
    KB("wallNonPassable", c->nonPass);
    KS("doorState", c->doorState);
    KB("doorTrapped", c->doorTrapped);
    KI("terrainTransitionResidue", c->residue);
    KS("drawbridgeDirection", c->dbDir);
    KS("drawbridgeSubstrate", c->dbSub);
    KB("sinkLootedPudding", c->sinkPudding);
    KB("sinkLootedDishwasher", c->sinkDishwasher);
    KB("sinkLootedRing", c->sinkRing);
    KB("treeLooted", c->treeLooted);
    KB("treeSwarmReleased", c->treeSwarm);
    KB("throneLooted", c->throneLooted);
    KB("fountainLooted", c->fountainLooted);
    KB("fountainWarned", c->fountainWarned);
    KS("ladderDirection", c->ladder);
    KS("iceOrigin", c->ice);
    KB("graveEmpty", c->graveEmpty);
    KS("altarAlignment", c->altar);
    KB("altarShrine", c->altarShrine);
    KB("altarSanctum", c->altarSanctum);
}

static void
put_terrain_flag_state(int typ, int fl)
{
    struct cell c;

    project_flags(typ, fl, 0, &c);
    obj_begin();
    KS("terrain", c.terrain);
    put_flag_fields(&c);
    obj_end();
}

static void
read_cell(coordxy x, coordxy y, struct cell *c)
{
    struct rm *lev = &levl[x][y];

    project_flags(lev->typ, lev->flags, lev->horizontal, c);
    if (lev->typ == SDOOR)
        c->arborealSdoor = lev->candig;
    else
        c->digDown = lev->candig;
    c->lit = lev->lit;
    c->wasLit = lev->waslit;
    c->seenv = lev->seenv;
    c->roomEdge = lev->edge;
    if (lev->roomno == SHARED || lev->roomno == SHARED_PLUS)
        c->roomSearch = valkey(LSK_ROOMSEARCH, lev->roomno);
    else if (lev->roomno >= ROOMOFFSET)
        c->room = lev->roomno - ROOMOFFSET;
}

/* one map column: every square, row by row (cellOrder row-major-yx) */
#define CELLS(x, y) for (y = 0; y < ROWNO; y++) for (x = 0; x < COLNO; x++)

enum colkind { C_STR, C_INT, C_BOOL, C_ROOM };

/* whether a written column array holds only its default (null, false, 0,
   or "stone" for terrain) in every cell */
static boolean
all_default(const char *p)
{
    p = strchr(p, '[') + 1;
    for (;;) {
        size_t n = strcspn(p, ",]");

        if (!((n == 4 && !strncmp(p, "null", 4))
              || (n == 5 && !strncmp(p, "false", 5))
              || (n == 1 && *p == '0')
              || (n == 7 && !strncmp(p, "\"stone\"", 7))))
            return FALSE;
        if (p[n] == ']')
            return TRUE;
        p += n + 1;
    }
}

/* one map column; an all-default column is left out (FIELDS.md 8.2: an
   absent column is its default everywhere) */
static void
put_column(const char *name, int which)
{
    coordxy x, y;
    struct cell c;
    size_t start = olen;
    unsigned char comma = need_comma[jdepth];

    key(name);
    arr_begin();
    CELLS(x, y) {
        read_cell(x, y, &c);
        switch (which) {
        case 0: v_str(c.terrain); break;
        case 1: v_str(c.orientation); break;
        case 2: if (c.wallMode < 0) v_null(); else v_int(c.wallMode); break;
        case 3: v_bool(c.nonDig); break;
        case 4: v_bool(c.nonPass); break;
        case 5: v_str(c.doorState); break;
        case 6: v_bool(c.doorTrapped); break;
        case 7: v_int(c.residue); break;
        case 8: v_str(c.dbDir); break;
        case 9: v_str(c.dbSub); break;
        case 10: v_bool(c.sinkPudding); break;
        case 11: v_bool(c.sinkDishwasher); break;
        case 12: v_bool(c.sinkRing); break;
        case 13: v_bool(c.treeLooted); break;
        case 14: v_bool(c.treeSwarm); break;
        case 15: v_bool(c.throneLooted); break;
        case 16: v_bool(c.fountainLooted); break;
        case 17: v_bool(c.fountainWarned); break;
        case 18: v_bool(c.fountainBlessed); break;
        case 19: v_str(c.ladder); break;
        case 20: v_str(c.ice); break;
        case 21: v_bool(c.graveEmpty); break;
        case 22: v_bool(c.graveDisturbed); break;
        case 23: v_str(c.altar); break;
        case 24: v_bool(c.altarShrine); break;
        case 25: v_bool(c.altarSanctum); break;
        case 26: v_bool(c.digDown); break;
        case 27: v_bool(c.arborealSdoor); break;
        case 28: v_bool(c.lit); break;
        case 29: v_bool(c.wasLit); break;
        case 30: v_int(c.seenv); break;
        case 31: v_str(c.roomSearch); break;
        case 32: if (c.room < 0) v_null(); else v_id("room", c.room); break;
        case 33: v_bool(c.roomEdge); break;
        }
    }
    arr_end();
    if (all_default(out + start)) {
        olen = start, out[olen] = 0;
        need_comma[jdepth] = comma;
    }
}

static const char *const column_names[] = {
    "terrain", "orientation", "wallMode", "wallNonDiggable",
    "wallNonPassable", "doorState", "doorTrapped", "terrainTransitionResidue",
    "drawbridgeDirection", "drawbridgeSubstrate", "sinkLootedPudding",
    "sinkLootedDishwasher", "sinkLootedRing", "treeLooted",
    "treeSwarmReleased", "throneLooted", "fountainLooted", "fountainWarned",
    "fountainBlessed", "ladderDirection", "iceOrigin", "graveEmpty",
    "graveDisturbed", "altarAlignment", "altarShrine", "altarSanctum",
    "digDownAllowed", "arborealSecretDoor", "lit", "wasLit",
    "seenDirections", "roomMembershipSearch", "room", "roomEdge", 0
};

static void
put_map(void)
{
    coordxy x, y;
    int i;

    key("map");
    obj_begin();
    KI("width", COLNO);
    KI("height", ROWNO);
    KS("cellOrder", "row-major-yx");
    key("columns");
    obj_begin();
    for (i = 0; column_names[i]; i++)
        put_column(column_names[i], i);
    obj_end();
    key("memory");
    obj_begin();
    key("rememberedGlyph");
    arr_begin();
    CELLS(x, y) put_remembered_glyph(levl[x][y].glyph);
    arr_end();
    key("lastSeenTerrain");
    arr_begin();
    CELLS(x, y) v_str(tbl(LSK_TERRAIN, LSK_TERRAIN_N, svl.lastseentyp[x][y]));
    arr_end();
    obj_end();
    obj_end();
}

/* ---- 8, 9: a level document (the current level's globals) ---------------- */

extern void ext_hero_track(int *count, int *next, coord **slots); /* track.c */

static void
put_rect(const char *k, int lx, int ly, int hx, int hy)
{
    key(k);
    obj_begin();
    KI("lowX", lx), KI("highX", hx), KI("lowY", ly), KI("highY", hy);
    obj_end();
}

static void
put_dest(const char *k, dest_area *d)
{
    key(k);
    obj_begin();
    put_rect("area", d->lx, d->ly, d->hx, d->hy);
    put_rect("exclusionArea", d->nlx, d->nly, d->nhx, d->nhy);
    obj_end();
}

static void
put_level_flags(void)
{
    struct levelflags *f = &svl.level.flags;

    key("flags");
    obj_begin();
    KI("fountainCount", f->nfountains);
    KI("sinkCount", f->nsinks);
    KB("hasShop", f->has_shop);
    KB("hasVault", f->has_vault);
    KB("hasZoo", f->has_zoo);
    KB("hasCourt", f->has_court);
    KB("hasMorgue", f->has_morgue);
    KB("hasBeehive", f->has_beehive);
    KB("hasBarracks", f->has_barracks);
    KB("hasTemple", f->has_temple);
    KB("hasSwamp", f->has_swamp);
    KB("noTeleport", f->noteleport);
    KB("hardFloor", f->hardfloor);
    KB("noMagicMapping", f->nommap);
    KB("heroMemory", f->hero_memory);
    KB("shortSightedMonsters", f->shortsighted);
    KB("graveyard", f->graveyard);
    KB("sokobanRules", f->sokoban_rules);
    KB("maze", f->is_maze_lev);
    KB("cavernous", f->is_cavernous_lev);
    KB("arboreal", f->arboreal);
    KB("hasTown", f->has_town);
    KB("wizardBones", f->wizard_bones);
    KB("corridorMaze", f->corrmaze);
    KB("randomMonsterGeneration", f->rndmongen);
    KB("deathDrops", f->deathdrops);
    KB("noAutoSearch", f->noautosearch);
    KB("fumaroles", f->fumaroles);
    KB("stormy", f->stormy);
    KI("temperature", f->temperature);
    K64("stasisUntilMove", f->stasis_until);
    obj_end();
}

/* a room's ID number: its slot in rooms[] (subrooms from MAXNROFROOMS + 1) */
static int
room_index(struct mkroom *r)
{
    return (int) (r - svr.rooms);
}

static void
put_room(struct mkroom *r)
{
    char b[32];
    int i;

    Sprintf(b, "room:%d", room_index(r));
    key(b);
    obj_begin();
    KS("id", b);
    put_rect("bounds", r->lx, r->ly, r->hx, r->hy);
    KS("type", tbl(LSK_ROOMTYPE, LSK_ROOMTYPE_N, r->rtype));
    KS("originalType", tbl(LSK_ROOMTYPE, LSK_ROOMTYPE_N, r->orig_rtype));
    KB("lit", r->rlit);
    KB("needsFilling", r->needfill);
    if (r->needfill == 2)
        KS("fillingMode", "level flags only");
    KB("needsJoining", r->needjoining);
    KI("firstDoorIndex", r->fdoor);
    KI("doorCount", r->doorct);
    KB("irregular", r->irregular);
    KI("roomNumberIndex", r->roomnoidx);
    key("subrooms");
    arr_begin();
    for (i = 0; i < r->nsubrooms; i++)
        v_id("room", room_index(r->sbrooms[i]));
    arr_end();
    key("resident"), v_monref(r->resident);
    obj_end();
}


/* every object owned by this level: floor, buried, and monsters' packs */
static void
put_level_objects(void)
{
    struct obj *o;
    struct monst *m;

    key("objects");
    obj_begin();
    for (o = fobj; o; o = o->nobj)
        put_object_tree(o);
    for (o = svl.level.buriedobjlist; o; o = o->nobj)
        put_object_tree(o);
    for (m = fmon; m; m = m->nmon)
        for (o = m->minvent; o; o = o->nobj)
            put_object_tree(o);
    obj_end();
}

/* 9.7: the level's gas clouds, in table order */
static void
put_regions(void)
{
    NhRegion *r;
    char b[32];
    int i, k;

    key("regions");
    obj_begin();
    for (i = 0; (r = ext_region(i)) != 0; i++) {
        Sprintf(b, "region:%d", i + 1);
        key(b);
        obj_begin();
        KS("id", b);
        KS("kind", "gas cloud");
        key("rectangles");
        arr_begin();
        for (k = 0; k < r->nrects; k++) {
            obj_begin();
            KI("lowX", r->rects[k].lx), KI("highX", r->rects[k].hx);
            KI("lowY", r->rects[k].ly), KI("highY", r->rects[k].hy);
            obj_end();
        }
        arr_end();
        key("attachment");
        obj_begin();
        if (r->attach_2_u) {
            KS("kind", "hero");
        } else if (r->attach_2_m) {
            KS("kind", "monster");
            key("monster"), v_ref_in(level_part, "monsters", "monster",
                                     r->attach_2_m);
        } else {
            KS("kind", "none");
        }
        obj_end();
        KS("enterMessage", r->enter_msg);
        KS("leaveMessage", r->leave_msg);
        key("expirationMove");
        if (r->ttl == -1L)
            v_null();
        else
            v_i64((long long) svm.moves + r->ttl);
        KB("heroInside", hero_inside(r));
        KB("blamedOnHero", heros_fault(r));
        key("monstersInside");
        arr_begin();
        for (k = 0; k < r->n_monst; k++)
            v_id("monster", r->monsters[k]);
        arr_end();
        KI("monsterRosterCapacity", leaving ? r->n_monst : r->max_monst);
        KB("visible", r->visible);
        KS("displaySymbol", r->arg.a_int ? "poison cloud" : "cloud");
        KI("damage", r->arg.a_int);
        key("extensions"), obj_begin(), obj_end();
        obj_end();
    }
    obj_end();
}

/* 9.6: the level's long worms, by worm number */
static void
put_worms(void)
{
    static coord segs[COLNO * ROWNO];
    struct monst *m;
    long grow;
    char b[32];
    int i, k, n;

    key("worms");
    obj_begin();
    for (i = 1; i < MAX_NUM_WORMS; i++) {
        if ((n = ext_worm_segments(i, segs, SIZE(segs), &grow)) < 0)
            continue;
        for (m = fmon; m && m->wormno != i; m = m->nmon)
            continue;
        Sprintf(b, "worm:%d", i);
        key(b);
        obj_begin();
        KS("id", b);
        key("monster"), v_monref(m);
        key("segments");
        arr_begin();
        for (k = 0; k < n; k++)
            v_coord(segs[k].x, segs[k].y);
        arr_end();
        K64("nextGrowthMove", grow);
        obj_end();
    }
    obj_end();
}

static void
put_level_document(void)
{
    struct monst *m;
    struct obj *o;
    struct trap *t;
    struct engr *e;
    stairway *st;
    struct damage *dmg;
    struct cemetery *cem;
    struct exclusion_zone *z;
    light_source *ls;
    int i, count, next, ndoors;
    long wgrow;
    coord *slots;
    coordxy x, y;
    char b[64];

    obj_begin();
    KS("format", "nethack-livesnap-level-1");
    KI("schemaVersion", 1);
    key("ruleset");
    obj_begin();
    KS("name", "NetHack"), KS("version", "5.0.0"), KS("variant", "upstream");
    obj_end();
    KS("partId", level_part);
    KS("levelId", level_part);
    key("identity"), put_level_address(&u.uz);
    K64("lastActiveMove", leaving ? level_moves : svm.moves);
    /* a level in its file has as many region slots as regions */
    KI("regionAllocationCapacity", leaving ? svn.n_regions : gm.max_regions);
    put_level_flags();
    key("arrival");
    obj_begin();
    put_dest("upDestination", &svu.updest);
    put_dest("downDestination", &svd.dndest);
    obj_end();
    put_map();
    /* a level in its file has the doors getlev counts from its rooms (a
       door added after the last room, such as a vault niche's, drops out) */
    ndoors = !leaving ? gd.doorindex
             : svn.nroom ? svr.rooms[svn.nroom - 1].fdoor
                               + svr.rooms[svn.nroom - 1].doorct
             : 0;
    key("doors");
    arr_begin();
    for (i = 0; i < ndoors; i++)
        v_coord(svd.doors[i].x, svd.doors[i].y);
    arr_end();
    key("rooms");
    obj_begin();
    for (i = 0; i < svn.nroom; i++)
        put_room(&svr.rooms[i]);
    for (i = 0; i < gn.nsubroom; i++)
        put_room(&gs.subrooms[i]);
    obj_end();
    key("roomOrder");
    arr_begin();
    for (i = 0; i < svn.nroom; i++)
        v_id("room", room_index(&svr.rooms[i]));
    for (i = 0; i < gn.nsubroom; i++)
        v_id("room", room_index(&gs.subrooms[i]));
    arr_end();

    key("entities");
    obj_begin();
    key("monsters");
    obj_begin();
    for (m = fmon; m; m = m->nmon)
        put_monster_entry(m);
    obj_end();
    put_level_objects();
    key("traps");
    obj_begin();
    for (t = gf.ftrap; t; t = t->ntrap) {
        Sprintf(b, "trap:%d:%d", t->tx, t->ty);
        key(b);
        obj_begin();
        KS("id", b);
        KC("position", t->tx, t->ty);
        KS("type", tbl(LSK_TRAP, LSK_TRAP_N, t->ttyp));
        key("destinationLevel");
        if (t->ttyp == LEVEL_TELEP || t->ttyp == MAGIC_PORTAL
            || t->ttyp == TRAPDOOR || t->ttyp == HOLE)
            v_level(&t->dst);
        else
            v_null();
        KB("seen", t->tseen);
        KB("triggeredOnce", t->once);
        KB("madeByHero", t->madeby_u);
        if (t->ttyp == TELEP_TRAP && t->teledest.x > 0)
            KC("destinationPosition", t->teledest.x, t->teledest.y);
        if (t->ttyp == ROLLING_BOULDER_TRAP) {
            KC("launchPosition", t->launch.x, t->launch.y);
            KC("secondaryLaunchPosition", t->launch2.x, t->launch2.y);
        }
        if (t->ttyp == PIT || t->ttyp == SPIKED_PIT)
            KI("adjacentPitMask", t->conjoined);
        if (t->ttyp == SQKY_BOARD)
            KI("noteIndex", t->tnote);
        key("extensions"), obj_begin(), obj_end();
        obj_end();
    }
    obj_end();
    key("engravings");
    obj_begin();
    for (e = head_engr; e; e = e->nxt_engr) {
        Sprintf(b, "engraving:%d:%d", e->engr_x, e->engr_y);
        key(b);
        obj_begin();
        KS("id", b);
        KC("position", e->engr_x, e->engr_y);
        KS("type", engraving_types[e->engr_type <= 6 ? e->engr_type : 0]);
        K64("completionMove", e->engr_time);
        KS("actualText", e->engr_txt[actual_text]);
        KS("rememberedText", e->engr_txt[remembered_text]);
        KS("pristineText", e->engr_txt[pristine_text]);
        /* wiping can leave leading erased characters behind the visible
           text (wipe_engr_at), which a level save writes back */
        if (e->engr_txt[actual_text] != engr_text_space(e))
            KS("recoverableText", engr_text_space(e));
        if (e->engr_txt[remembered_text] != engr_text_space(e) + e->engr_szeach)
            KS("recoverableRememberedText", engr_text_space(e) + e->engr_szeach);
        KB("guardsObjects", e->guardobjects);
        KB("wipeproof", e->nowipeout);
        KB("read", e->eread);
        KB("revealed", e->erevealed);
        key("extensions"), obj_begin(), obj_end();
        obj_end();
    }
    obj_end();
    key("stairs");
    obj_begin();
    for (st = gs.stairs; st; st = st->next) {
        Sprintf(b, "stair:%d:%d", st->sx, st->sy);
        key(b);
        obj_begin();
        KS("id", b);
        KC("position", st->sx, st->sy);
        KB("up", st->up);
        KB("ladder", st->isladder);
        key("destinationLevel"), v_level(&st->tolev);
        KB("traversedByHero", st->u_traversed);
        key("extensions"), obj_begin(), obj_end();
        obj_end();
    }
    obj_end();
    put_regions();
    key("lightSources");
    obj_begin();
    for (ls = gl.light_base; ls; ls = ls->next)
        if (!strcmp(light_part(ls), level_part))
            put_light_source(ls, FALSE);
    obj_end();
    put_worms();
    key("cemetery");
    arr_begin();
    for (cem = svl.level.bonesinfo; cem; cem = cem->next) {
        obj_begin();
        KS("who", cem->who);
        KS("deathReason", cem->how);
        KS("deathDatetime", cem->when);
        KC("position", cem->frpx, cem->frpy);
        KB("known", cem->bonesknown);
        obj_end();
    }
    arr_end();
    key("shopDamage");
    arr_begin();
    for (dmg = svl.level.damagelist; dmg; dmg = dmg->next) {
        obj_begin();
        K64("createdMove", dmg->when);
        K64("repairCost", dmg->cost);
        KC("position", dmg->place.x, dmg->place.y);
        key("originalTerrain"), put_terrain_flag_state(dmg->typ, dmg->flags);
        obj_end();
    }
    arr_end();
    obj_end();

    key("ordering");
    obj_begin();
    key("monsters");
    arr_begin();
    for (m = fmon; m; m = m->nmon)
        v_id("monster", m->m_id);
    arr_end();
    key("floorObjects");
    arr_begin();
    for (o = fobj; o; o = o->nobj)
        v_id("object", o->o_id);
    arr_end();
    key("buriedObjects");
    arr_begin();
    for (o = svl.level.buriedobjlist; o; o = o->nobj)
        v_id("object", o->o_id);
    arr_end();
    key("piles");
    arr_begin();
    for (y = 0; y < ROWNO; y++)
        for (x = 0; x < COLNO; x++)
            if (svl.level.objects[x][y]) {
                obj_begin();
                KC("at", x, y);
                key("objects");
                arr_begin();
                for (o = svl.level.objects[x][y]; o; o = o->nexthere)
                    v_id("object", o->o_id);
                arr_end();
                obj_end();
            }
    arr_end();
    key("traps");
    arr_begin();
    for (t = gf.ftrap; t; t = t->ntrap) {
        Sprintf(b, "trap:%d:%d", t->tx, t->ty);
        v_str(b);
    }
    arr_end();
    key("engravings");
    arr_begin();
    for (e = head_engr; e; e = e->nxt_engr) {
        Sprintf(b, "engraving:%d:%d", e->engr_x, e->engr_y);
        v_str(b);
    }
    arr_end();
    key("stairs");
    arr_begin();
    for (st = gs.stairs; st; st = st->next) {
        Sprintf(b, "stair:%d:%d", st->sx, st->sy);
        v_str(b);
    }
    arr_end();
    key("regions");
    arr_begin();
    for (i = 0; ext_region(i); i++)
        v_id("region", i + 1);
    arr_end();
    key("lightSources");
    arr_begin();
    for (ls = gl.light_base; ls; ls = ls->next)
        if (!strcmp(light_part(ls), level_part))
            put_light_id(ls);
    arr_end();
    key("worms");
    arr_begin();
    for (i = 1; i < MAX_NUM_WORMS; i++)
        if (ext_worm_segments(i, (coord *) 0, 0, &wgrow) >= 0)
            v_id("worm", i);
    arr_end();
    obj_end();

    key("exclusions");
    arr_begin();
    for (z = sve.exclusion_zones; z; z = z->next) {
        static const char *const zones[] = {
            "down stair", "up stair", "portal", "branch", "teleport",
            "up teleport", "down teleport", "monster generation"
        };

        obj_begin();
        KS("type", (z->zonetype >= 0 && z->zonetype < SIZE(zones))
                       ? zones[z->zonetype] : "teleport");
        put_rect("rectangle", z->lx, z->ly, z->hx, z->hy);
        obj_end();
    }
    arr_end();
    ext_hero_track(&count, &next, &slots);
    key("heroTrack");
    obj_begin();
    KI("capacity", 100);
    KI("count", count);
    KI("nextIndex", next);
    key("slots");
    arr_begin();
    for (i = 0; i < 100; i++)
        v_coord(slots[i].x, slots[i].y);
    arr_end();
    obj_end();
    KN("waterLevel");
    key("specialState");
    obj_begin();
    KS("kind", "none");
    key("data"), obj_begin(), obj_end();
    obj_end();
    key("extensions");
    obj_begin();
    ext_put_level_extensions();
    obj_end();
    obj_end();
}

/* ---- 9.4: light sources -------------------------------------------------- */

static void
light_id(light_source *ls, char *b)
{
    if (ls->type == LS_OBJECT)
        Sprintf(b, "light:object:%u", ((struct obj *) ls->id.a_obj)->o_id);
    else if (ls->id.a_monst == &gy.youmonst)
        Strcpy(b, "light:hero");
    else
        Sprintf(b, "light:monster:%u", ((struct monst *) ls->id.a_monst)->m_id);
}

static void
put_light_id(light_source *ls)
{
    char b[64];

    light_id(ls, b);
    v_str(b);
}

static void
put_light_source(light_source *ls, boolean global)
{
    char b[64];

    (void) global;
    light_id(ls, b);
    key(b);
    obj_begin();
    KS("id", b);
    key("target");
    if (ls->type == LS_OBJECT)
        v_objref(ls->id.a_obj);
    else if (ls->id.a_monst == &gy.youmonst)
        v_null();
    else
        v_monref(ls->id.a_monst);
    KI("radius", ls->range);
    KB("heroAttached", ls->type == LS_MONSTER && ls->id.a_monst == &gy.youmonst);
    key("extensions"), obj_begin(), obj_end();
    obj_end();
}

/* ---- 11.1: the dungeon -------------------------------------------------- */

static const char *
amask_align(int amask)
{
    return amask == AM_CHAOTIC ? "chaotic" : amask == AM_NEUTRAL ? "neutral"
           : amask == AM_LAWFUL ? "lawful" : "unaligned";
}

static void
put_branch_end(const char *k, d_level *lev)
{
    key(k);
    obj_begin();
    if (lev->dnum >= svn.n_dgns || lev->dlevel <= 0) {
        KS("kind", "unplaced");
    } else {
        KS("kind", "level");
        key("level"), v_level(lev);
        KN("position");
    }
    obj_end();
}

/* The alignment order the dungeon's themed-room script shuffled when it
   loaded (nhlib.lua's `align`), or null while it is not loaded. */
static void
put_themed_order(int dnum)
{
    lua_State *L = (lua_State *) gl.luathemes[dnum];
    int i;

    if (!L) {
        v_null();
        return;
    }
    arr_begin();
    lua_getglobal(L, "align");
    for (i = 1; i <= 3; i++) {
        const char *a = (lua_rawgeti(L, -1, i), lua_tostring(L, -1));

        v_str(!a ? "neutral" : !strcmp(a, "law") ? "lawful"
              : !strcmp(a, "chaos") ? "chaotic" : "neutral");
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    arr_end();
}

static void
put_dungeon_state(void)
{
    int i, k;
    branch *br;
    s_level *sl;
    char b[32];
    static const char *const br_types[] = { "stairs", "no endpoint A",
                                            "no endpoint B", "portal" };

    key("dungeon");
    obj_begin();
    key("dungeons");
    obj_begin();
    for (i = 0; i < svn.n_dgns; i++) {
        dungeon *d = &svd.dungeons[i];
        char bone[2];

        key(LSK_DUNGEON[i]);
        obj_begin();
        KS("displayName", dungeon_name(i));
        KS("prototype", d->proto);
        bone[0] = d->boneid, bone[1] = 0;
        KS("bonesKey", bone);
        KS("fillLevel", d->fill_lvl);
        KS("themedRooms", d->themerms);
        KI("entryLevelNumber", d->entry_lev);
        KI("reachedLevelNumber", d->dunlev_ureached);
        KI("levelCount", d->num_dunlevs);
        KI("ledgerStart", d->ledger_start);
        KI("depthStart", d->depth_start);
        KS("alignment", amask_align(d->flags.align));
        KB("hellish", d->flags.hellish);
        KB("mazeLike", d->flags.maze_like);
        KB("rogueLike", d->flags.rogue_like);
        KB("unconnected", d->flags.unconnected);
        key("themedRoomsAlignmentOrder"), put_themed_order(i);
        obj_end();
    }
    obj_end();
    key("branches");
    obj_begin();
    for (br = svb.branches; br; br = br->next) {
        Sprintf(b, "branch:%d", br->id);
        key(b);
        obj_begin();
        KS("id", b);
        put_branch_end("endpointA", &br->end1);
        put_branch_end("endpointB", &br->end2);
        KS("type", br_types[br->type & 3]);
        KS("endOrientation", br->end1_up ? "endpoint A upward"
                                         : "endpoint B upward");
        obj_end();
    }
    obj_end();
    key("branchOrder");
    arr_begin();
    for (br = svb.branches; br; br = br->next)
        v_id("branch", br->id);
    arr_end();
    key("specialLevels");
    obj_begin();
    for (sl = svs.sp_levchn, k = 1; sl; sl = sl->next, k++) {
        char bone[2];

        Sprintf(b, "special:%d", k);
        key(b);
        obj_begin();
        KS("key", sl->proto);
        key("level"), v_level(&sl->dlevel);
        bone[0] = sl->boneid, bone[1] = 0;
        KS("bonesKey", bone);
        KI("variantCount", sl->rndlevs);
        KS("alignment", amask_align(sl->flags.align));
        key("flags");
        obj_begin();
        KB("town", sl->flags.town);
        KB("hellish", sl->flags.hellish);
        KB("mazeLike", sl->flags.maze_like);
        KB("rogueLike", sl->flags.rogue_like);
        KB("unconnected", sl->flags.unconnected);
        obj_end();
        obj_end();
    }
    obj_end();
    key("specialLevelOrder");
    arr_begin();
    for (sl = svs.sp_levchn, k = 1; sl; sl = sl->next, k++)
        v_id("special", k);
    arr_end();
    put_generated_levels();
    KS("mainDungeon", LSK_DUNGEON[0]);
    KS("minesDungeon", LSK_DUNGEON[mines_dnum]);
    KS("questDungeon", LSK_DUNGEON[quest_dnum]);
    KS("sokobanDungeon", LSK_DUNGEON[sokoban_dnum]);
    KS("tutorialDungeon", LSK_DUNGEON[tutorial_dnum]);
    KS("towerDungeon", LSK_DUNGEON[tower_dnum]);
    key("levelAnchors");
    obj_begin();
    key("oracle"), v_level(&oracle_level);
    key("medusa"), v_level(&medusa_level);
    key("castle"), v_level(&stronghold_level);
    key("valley"), v_level(&valley_level);
    key("sanctum"), v_level(&sanctum_level);
    key("waterPlane"), v_level(&water_level);
    key("firePlane"), v_level(&fire_level);
    key("airPlane"), v_level(&air_level);
    key("earthPlane"), v_level(&earth_level);
    key("astralPlane"), v_level(&astral_level);
    key("questHome"), v_level(&qstart_level);
    key("questLocate"), v_level(&qlocate_level);
    key("questGoal"), v_level(&nemesis_level);
    key("minesEnd"), v_level(&mineend_level);
    key("sokobanEnd"), v_level(&sokoend_level);
    key("asmodeus"), v_level(&asmodeus_level);
    key("baalzebub"), v_level(&baalzebub_level);
    key("bigRoom"), v_level(&bigroom_level);
    key("fakeWizardPortal"), v_level(&portal_level);
    key("juiblex"), v_level(&juiblex_level);
    key("knox"), v_level(&knox_level);
    key("orcus"), v_level(&orcus_level);
    key("rogueLevel"), v_level(&rogue_level);
    key("wizardTower1"), v_level(&wiz1_level);
    key("wizardTower2"), v_level(&wiz2_level);
    key("wizardTower3"), v_level(&wiz3_level);
    obj_end();
    KS("planeBubbleTraversal", ext_plane_bubble_up() ? "forward" : "reverse");
    key("invocationPosition");
    if (svi.inv_pos.x)
        v_coord(svi.inv_pos.x, svi.inv_pos.y);
    else
        v_null();
    obj_end();
}

/* GeneratedLevel records: a level with a part, a mapseen record, or the
   VISITED bit (section 11.1) */
static void
put_generated_levels(void)
{
    int i;
    d_level lev;
    mapseen *ms;

    key("generatedLevels");
    obj_begin();
    for (i = 1; i < MAXLINFO; i++) {
        boolean has_part = (svl.level_info[i].flags & LFILE_EXISTS) != 0
                           || i == ledger_no(&u.uz);
        boolean visited = (svl.level_info[i].flags & VISITED) != 0;

        if (i > maxledgerno())
            break;
        lev.dnum = ledger_to_dnum(i);
        lev.dlevel = ledger_to_dlev(i);
        for (ms = svm.mapseenchn; ms; ms = ms->next)
            if (on_level(&ms->lev, &lev))
                break;
        if (!has_part && !visited && !ms)
            continue;
        key(level_name(i));
        obj_begin();
        key("level"), v_level(&lev);
        key("address"), put_level_address(&lev);
        KB("visited", visited);
        KB("partExists", has_part);
        KS("annotation", ms ? ms->custom : (char *) 0);
        obj_end();
    }
    obj_end();
}

/* ---- 11.2: knowledge ---------------------------------------------------- */

static void
put_knowledge(void)
{
    int i;
    mapseen *ms;

    key("knowledge");
    obj_begin();
    key("objectDiscoveries");
    arr_begin();
    for (i = 0; i < NUM_OBJECTS; i++)
        if (svd.disco[i])
            v_str(OBJKEY(svd.disco[i]));
    arr_end();
    key("objectTypeKnowledge");
    obj_begin();
    for (i = 0; i < NUM_OBJECTS + ext_nobjs; i++) {
        if (i < NUM_OBJECTS && !OBJ_NAME(objects[i]))
            continue; /* an appearance-only slot */
        key(OBJKEY(i));
        obj_begin();
        KB("nameKnown", objects[i].oc_name_known);
        KB("encountered", objects[i].oc_encountered);
        KS("userName", objects[i].oc_uname);
        put_price_bounds(i);
        obj_end();
    }
    obj_end();
    key("levelOverview");
    obj_begin();
    for (ms = svm.mapseenchn; ms; ms = ms->next)
        put_level_memory(ms);
    obj_end();
    key("eggKnowledge");
    obj_begin();
    for (i = LOW_PM; i < NUMMONS; i++)
        if (svm.mvitals[i].mvflags & MV_KNOWS_EGG)
            KB(MONKEY(i), TRUE);
    obj_end();
    key("extensions"), obj_begin(), obj_end();
    obj_end();
}

/* ---- 11.3: progress ----------------------------------------------------- */

extern void ext_artifact_bits(int, boolean *); /* artifact.c: the 9 bits */
extern int ext_artifact_discovered(int);       /* artidisco[i], or 0 */

static void
put_progress(void)
{
    int i;
    struct kinfo *k;
    static const char *const formats[] = { "killed by an", "killed by",
                                           "no prefix" };
    static const char *const bit_names[] = {
        "exists", "found", "gift", "wish", "named", "viaDip",
        "levelDefined", "bones", "randomlyGenerated"
    };

    key("progress");
    obj_begin();
    key("quest");
    obj_begin();
    KB("firstHomeReached", svq.quest_status.first_start);
    KB("metLeader", svq.quest_status.met_leader);
    KI("readinessRejections", svq.quest_status.not_ready);
    KB("leaderAngry", svq.quest_status.pissed_off);
    KB("questAssigned", svq.quest_status.got_quest);
    KB("leaderKilled", svq.quest_status.killed_leader);
    KB("firstLocateReached", svq.quest_status.first_locate);
    KB("metIntermediary", svq.quest_status.met_intermed);
    KB("finalQuestAssigned", svq.quest_status.got_final);
    KI("goalVisits", svq.quest_status.made_goal);
    KB("metNemesis", svq.quest_status.met_nemesis);
    KB("nemesisKilled", svq.quest_status.killed_nemesis);
    KB("fightingNemesis", svq.quest_status.in_battle);
    KB("cheatingDetected", svq.quest_status.cheater);
    KB("touchedArtifact", svq.quest_status.touched_artifact);
    KB("offeredArtifact", svq.quest_status.offered_artifact);
    KB("receivedThanks", svq.quest_status.got_thanks);
    KS("leaderGender", LSK_GENDER[svq.quest_status.ldrgend & 3]);
    KS("nemesisGender", LSK_GENDER[svq.quest_status.nemgend & 3]);
    KS("deityGender", LSK_GENDER[svq.quest_status.godgend & 3]);
    KB("leaderDead", svq.quest_status.leader_is_dead);
    key("leader");
    if (svq.quest_status.leader_m_id)
        v_id("monster", svq.quest_status.leader_m_id);
    else
        v_null();
    obj_end();
    key("artifacts");
    obj_begin();
    for (i = 1; i <= NROFARTIFACTS + ext_narts; i++) {
        boolean bits[9];
        int b;

        ext_artifact_bits(i, bits);
        key(ls_artifact_key(i));
        obj_begin();
        for (b = 0; b < 9; b++)
            KB(bit_names[b], bits[b]);
        obj_end();
    }
    obj_end();
    key("artifactDiscoveryOrder");
    arr_begin();
    for (i = 0; ext_artifact_discovered(i); i++)
        v_str(ls_artifact_key(ext_artifact_discovered(i)));
    arr_end();
    key("monsterVitality");
    obj_begin();
    for (i = LOW_PM; i < NUMMONS + ext_nmons; i++) {
        struct mvitals *mv = &svm.mvitals[i];

        key(MONKEY(i));
        obj_begin();
        KI("born", mv->born);
        KI("died", mv->died);
        KB("genocided", mv->mvflags & G_GENOD);
        KB("extinct", mv->mvflags & G_EXTINCT);
        KB("seenClose", mv->seen_close);
        KB("photographed", mv->photographed);
        obj_end();
    }
    obj_end();
    /* by their place in the oracle file (rumors.c ext_oracle_index) */
    key("remainingOracles");
    arr_begin();
    if (svo.oracle_cnt && svo.oracle_loc)
        for (i = 0; i < (int) svo.oracle_cnt; i++)
            v_str(ext_oracle_key(ext_oracle_index(i)));
    arr_end();
    KS("castleTune", svt.tune);
    key("immediateKiller");
    if (*svk.killer.name) {
        obj_begin();
        KS("format", formats[svk.killer.format % 3]);
        KS("name", svk.killer.name);
        obj_end();
    } else {
        v_null();
    }
    key("delayedKillers");
    arr_begin();
    for (k = svk.killer.next; k; k = k->next) {
        obj_begin();
        KS("property", tbl(LSK_PROPERTY, LSK_PROPERTY_N, k->id));
        KS("format", formats[k->format % 3]);
        KS("name", k->name);
        obj_end();
    }
    arr_end();
    key("extensions"), obj_begin(), obj_end();
    obj_end();
}

/* ---- 11.4: static overlays ---------------------------------------------- */

static const char *
direction_key(int otyp)
{
    int dir = objects[otyp].oc_dir, cls = objects[otyp].oc_class;
    static const char *const strikes[] = {
        "none", "piercing", "slashing", "piercing and slashing", "whacking",
        "piercing and whacking", "slashing and whacking",
        "piercing, slashing, and whacking"
    };

    if (cls == WAND_CLASS || cls == SPBOOK_CLASS)
        return dir == NODIR ? "non-directional" : dir == IMMEDIATE
               ? "immediate" : dir == RAY ? "ray" : "not applicable";
    if (cls == WEAPON_CLASS
        || (cls == TOOL_CLASS && objects[otyp].oc_skill != P_NONE)
        || otyp == HEAVY_IRON_BALL || otyp == IRON_CHAIN)
        return strikes[dir & 7];
    return "none";
}

static void
put_overlay(int i, boolean appearance)
{
    struct objclass *oc = &objects[i];
    const char *descr = obj_descr[oc->oc_descr_idx].oc_descr;

    key(OBJKEY(i));
    obj_begin();
    KS("unidentifiedDescription", descr);
    KS("color", tbl(LSK_COLOR, LSK_COLOR_N, oc->oc_color));
    KS("material", tbl(LSK_MATERIAL, LSK_MATERIAL_N, oc->oc_material));
    KB("tough", oc->oc_tough);
    if (!appearance) {
        KI("generationProbability", oc->oc_prob);
        KS("directionBehavior", direction_key(i));
    }
    key("descriptionSource");
    if (oc->oc_descr_idx != i && i < NUM_OBJECTS)
        v_str(OBJKEY(oc->oc_descr_idx));
    else
        v_null();
    obj_end();
}

static void
put_static_overlays(void)
{
    struct fruit *f;
    int i;

    key("staticOverlays");
    obj_begin();
    key("fruits");
    arr_begin();
    for (f = gf.ffruit; f; f = f->nextf) {
        obj_begin();
        key("id"), v_id("fruit", f->fid);
        KS("name", f->fname);
        obj_end();
    }
    arr_end();
    key("objectDefinitions");
    obj_begin();
    for (i = 0; i < NUM_OBJECTS + ext_nobjs; i++)
        if (i >= NUM_OBJECTS || OBJ_NAME(objects[i]))
            put_overlay(i, FALSE);
    obj_end();
    key("appearanceDefinitions");
    obj_begin();
    for (i = 0; i < NUM_OBJECTS; i++)
        if (!OBJ_NAME(objects[i]))
            put_overlay(i, TRUE);
    obj_end();
    key("extensions"), obj_begin(), obj_end();
    obj_end();
}

/* ---- 12.1: command context ---------------------------------------------- */


static void
put_command_context(void)
{
    struct context_info *c = &svc.context;
    struct ext_statics *st = ext_statics();
    struct _cmd_queue *q;
    char b[8];

    key("commandContext");
    obj_begin();
    KI("wizardCount", c->no_of_wizards);
    KS("runMode", valkey(LSK_RUN, c->run));
    key("startingPet");
    if (c->startingpet_mid)
        v_id("monster", c->startingpet_mid);
    else
        v_null();
    key("startingPetSpecies");
    if (c->startingpet_typ != NON_PM && c->startingpet_mid)
        v_str(MONKEY(c->startingpet_typ));
    else
        v_null();
    key("currentFruit");
    if (c->current_fruit)
        v_id("fruit", c->current_fruit);
    else
        v_null();
    KI("mysteriousForceCounter", c->mysteryforce);
    KI("randomizedEscapeIntroducer", c->rndencode);
    KI("warningLevel", c->warnlevel);
    K64("nextAttributeCheckMove", c->next_attrib_check);
    K64("nextClairvoyanceMove", c->seer_turn);
    K64("lastSnickersneeMove", c->snickersnee_turn);
    K64("lastStethoscopeMove", c->stethoscope_seq);
    KI("makeObjectTrapWarningCount", st->mkobj_trap_warnings);
    KB("travel", c->travel);
    KB("firstTravelStep", c->travel1);
    KB("forceFight", c->forcefight);
    KB("suppressPickup", c->nopick);
    KB("madeAmulet", c->made_amulet);
    KB("monstersMoving", c->mon_moving);
    KB("heroMovesThisCycle", TRUE);
    KB("movementInProgress", c->mv);
    KB("objectBypassesPresent", c->bypasses);
    KB("doorOpenedThisMonsterTurn", c->door_opened);
    KB("resumeWish", c->resume_wish);
    K64("tipsShown", c->tips);
    KS("jingle", c->jingle);
    key("digging");
    obj_begin();
    KI("effort", c->digging.effort);
    key("level");
    if (c->digging.level.dlevel > 0)
        v_level(&c->digging.level);
    else
        v_null();
    KC("position", c->digging.pos.x, c->digging.pos.y);
    K64("lastDigMove", c->digging.lastdigtime);
    KB("down", c->digging.down);
    KB("chewing", c->digging.chew);
    KB("warned", c->digging.warned);
    KB("quiet", c->digging.quiet);
    obj_end();
    put_lock_attempt();
    key("tin");
    obj_begin();
    key("object"), v_objref(c->tin.tin);
    KI("usedTurns", c->tin.usedtime);
    KI("requiredTurns", c->tin.reqtime);
    obj_end();
    key("spellbook");
    obj_begin();
    key("object"), v_objref(c->spbook.book);
    KI("remainingDelay", c->spbook.delay);
    obj_end();
    key("takeoff");
    obj_begin();
    K64("remainingMask", c->takeoff.mask);
    K64("currentMask", c->takeoff.what);
    KI("remainingDelay", c->takeoff.delay);
    KB("cancelledPuttingOn", c->takeoff.cancelled_don);
    KS("verb", c->takeoff.disrobing);
    obj_end();
    key("meal");
    obj_begin();
    key("object"), v_objref(c->victual.piece);
    KI("usedTurns", c->victual.usedtime);
    KI("requiredTurns", c->victual.reqtime);
    KI("nutritionPerTurnCode", c->victual.nmod);
    KB("couldChoke", c->victual.canchoke);
    KB("fullWarningGiven", c->victual.fullwarn);
    KB("eating", c->victual.eating);
    KB("resetAtTurnEnd", c->victual.doreset);
    obj_end();
    key("engraving");
    obj_begin();
    KS("text", c->engraving.text);
    KI("nextCharacterIndex", c->engraving.nextc
                                 ? (int) (c->engraving.nextc - c->engraving.text)
                                 : 0);
    /* a finger is no object (engrave.c's &hands_obj) */
    key("stylus"), v_objref(c->engraving.stylus == &hands_obj
                                ? (struct obj *) 0 : c->engraving.stylus);
    KS("type", engraving_types[c->engraving.type <= 6 ? c->engraving.type : 0][0]
                   ? engraving_types[c->engraving.type] : "none");
    KC("position", c->engraving.pos.x, c->engraving.pos.y);
    KI("actionCount", c->engraving.actionct);
    obj_end();
    key("warningTarget");
    obj_begin();
    put_trait_set("objectTraits", c->warntype.obj);
    put_trait_set("polymorphedTraits", c->warntype.polyd);
    key("species");
    if (c->warntype.species)
        v_str(MONKEY(monsndx(c->warntype.species)));
    else
        v_null();
    obj_end();
    key("polearm");
    obj_begin();
    key("lastTarget"), v_monref(c->polearm.hitmon);
    obj_end();
    key("splitObjects");
    obj_begin();
    key("parent");
    if (c->objsplit.parent_oid)
        v_id("object", c->objsplit.parent_oid);
    else
        v_null();
    key("child");
    if (c->objsplit.child_oid)
        v_id("object", c->objsplit.child_oid);
    else
        v_null();
    obj_end();
    key("tribute");
    obj_begin();
    KB("enabled", c->tribute.enabled);
    KB("bookStocked", c->tribute.bookstock);
    KB("deathNoticed", c->tribute.Deathnotice);
    obj_end();
    key("novel");
    obj_begin();
    key("object");
    if (c->novel.id)
        v_id("object", c->novel.id);
    else
        v_null();
    KI("passageCount", c->novel.count);
    key("passageIndices");
    arr_begin();
    {
        int i;

        for (i = 0; i < c->novel.count && i < 30; i++)
            v_int(c->novel.pasg[i]);
    }
    arr_end();
    obj_end();
    key("achievementTracking");
    obj_begin();
    put_prize("minesPrize", c->achieveo.mines_prize_oid,
              c->achieveo.mines_prize_otyp);
    put_prize("sokobanPrize", c->achieveo.soko_prize_oid,
              c->achieveo.soko_prize_otyp);
    put_prize("castlePrize", c->achieveo.castle_prize_old,
              c->achieveo.castle_prize_otyp);
    KB("minetownReached", c->achieveo.minetn_reached);
    obj_end();
    key("lifeLists");
    obj_begin();
    K64("seenUpClose", c->lifelist.total_seen_upclose);
    K64("photographed", c->lifelist.total_photographed);
    obj_end();
    key("repeatCommand");
    arr_begin();
    for (q = gc.command_queue[CQ_REPEAT]; q; q = q->next) {
        obj_begin();
        switch (q->typ) {
        case CMDQ_KEY:
            KS("kind", "key");
            b[0] = q->key, b[1] = 0;
            KS("character", b);
            break;
        case CMDQ_EXTCMD:
            KS("kind", "command");
            KS("command", q->ec_entry ? q->ec_entry->ef_txt : "");
            break;
        case CMDQ_DIR:
            KS("kind", "direction");
            key("direction");
            obj_begin();
            KI("dx", q->dirx), KI("dy", q->diry), KI("dz", q->dirz);
            obj_end();
            break;
        case CMDQ_USER_INPUT:
            KS("kind", "user input");
            break;
        case CMDQ_INT:
            KS("kind", "integer");
            KI("value", q->intval);
            break;
        }
        obj_end();
    }
    arr_end();
    key("lastPushedBoulder");
    if (st->last_boulder_oid)
        v_id("object", st->last_boulder_oid);
    else
        v_null();
    K64("lastBoulderPushMessageMove", st->last_boulder_move);
    K64("lastMonsterCombatNoiseMove", st->noise_move);
    KB("lastMonsterCombatNoiseWasFar", st->noise_far);
    K64("lastWarningWailMove", st->wail_move);
    K64("lastShopkeeperFollowMessageMove", st->shk_follow_move);
    KC("lastHitPosition", gb.bhitpos.x, gb.bhitpos.y);
    KB("lastMonsterCorpseDestroyed", gd.disintegested);
    key("savedMealHungerCategory");
    if (st->saved_hunger_category >= 0)
        v_str(hunger_key(st->saved_hunger_category));
    else
        v_null();
    K64("lastShopkeeperPickComplaintMove", st->pick_complaint_move);
    KB("deferredDecorPending", st->deferred_decor);
    /* align_shift()'s cache, read only in the move it was made (FIELDS.md
       12.1: a cache from an earlier move is written as move 0, no level) */
    if (ext_align_oldmoves == svm.moves) {
        K64("monsterAlignmentCacheMove", ext_align_oldmoves);
        key("monsterAlignmentCacheSpecialLevel");
        v_level(ext_align_lev ? &ext_align_lev->dlevel : (d_level *) 0);
    } else {
        K64("monsterAlignmentCacheMove", 0);
        KN("monsterAlignmentCacheSpecialLevel");
    }
    KS("lastReportedBurden", tbl(LSK_BURDEN, LSK_BURDEN_N, go.oldcap));
    KI("inventoryLetterCursor", gl.lastinvnr);
    key("rememberedTravelTarget");
    if (iflags.travelcc.x > 0)
        v_coord(iflags.travelcc.x, iflags.travelcc.y);
    else
        v_null();
    KI("unsafeWaitWarningCount", st->unsafe_wait_count);
    KI("unsafeSearchWarningCount", st->unsafe_search_count);
    key("extensions"), obj_begin(), obj_end();
    obj_end();
}

/* ---- 12.2: history ------------------------------------------------------ */

extern int ext_message_history(const char ***texts, long **moves, int *count,
                               boolean *wrapped);   /* topl.c */
extern long ext_toplines_move(void);

static void
put_message(const char *text, long move)
{
    obj_begin();
    KS("text", text);
    if (move >= 0)
        K64("move", move);
    else
        KN("move");
    obj_end();
}

static void
put_history(void)
{
    const char **texts;
    long *moves;
    int i, n;
    boolean wrapped;
    struct gamelog_line *gl_;
    struct ext_statics *st = ext_statics();

    key("history");
    obj_begin();
    (void) ext_message_history(&texts, &moves, &n, &wrapped);
    key("messages");
    arr_begin();
    for (i = 0; i < n; i++)
        put_message(texts[i], moves[i]);
    arr_end();
    key("pendingMessage");
    if (*gt.toplines)
        put_message(gt.toplines, ext_toplines_move());
    else
        v_null();
    KI("messageRecallOffset", st->msg_recall_offset);
    KB("oldestAtNextWrite", wrapped);
    KS("repeatSuppressionMessage", gp.prevmsg);
    KS("lastMessageKind", st->last_msg_kind);
    key("lastHidingMonster");
    if (st->last_hider)
        v_id("monster", st->last_hider);
    else
        v_null();
    KB("whatDoesIntroShown", st->whatdoes_intro);
    KB("versionInformationInitialized", st->version_initialized);
    KB("simpleOptionsHelpEnabled", st->simple_options_help);
    KI("warningArtifactVisibleMonsterCount", st->warn_artifact_count);
    KI("autoSelectHintWithoutConfirmationCount", st->autoselect_hint1);
    KI("autoSelectHintWithConfirmationCount", st->autoselect_hint2);
    K64("returningWeaponMessageCooldownMove", st->returning_weapon_move);
    K64("elementalSiegeMessageCooldownMove", st->siege_move);
    KS("nextCleaverSweepDirection", st->cleaver_clockwise ? "clockwise"
                                                          : "counterclockwise");
    KS("pendingDelayedShapeChange", st->delayed_shape == 1 ? "polymorph"
                                    : st->delayed_shape == 2 ? "lycanthropy"
                                    : "none");
    K64("lastCannibalismCheckMove", st->cannibal_move);
    KS("lastMentionedDecor", tbl(LSK_TERRAIN, LSK_TERRAIN_N, st->last_decor));
    key("gameLog");
    arr_begin();
    for (gl_ = gg.gamelog; gl_; gl_ = gl_->next) {
        const struct ls_valkey *a;

        obj_begin();
        K64("move", gl_->turn);
        KS("text", gl_->text);
        key("attributes");
        arr_begin();
        for (a = LSK_GAMELOG; a->key; a++)
            if (gl_->flags & a->value)
                v_str(a->key);
        arr_end();
        obj_end();
    }
    arr_end();
    key("wishHistory");
    arr_begin();
    for (i = 0; i < st->nwishes; i++)
        v_str(st->wishes[i]);
    arr_end();
    obj_end();
}

/* ---- helpers used above ------------------------------------------------- */

static const char *
hunger_key(int uhs)
{
    static const char *const names[] = { "satiated", "not hungry", "hungry",
                                         "weak", "fainting", "fainted",
                                         "starved" };

    return (uhs >= 0 && uhs < SIZE(names)) ? names[uhs] : "not hungry";
}

static const char *
level_name(int ledger)
{
    static char b[32];

    Sprintf(b, "level:%d", ledger);
    return b;
}

/* KnowledgeState price bounds: null pairs when never observed */
static void
put_price_bounds(int otyp)
{
    struct objclass *oc = &objects[otyp];

    /* C's unseen sentinel is a reversed pair (shk.c), written null */
    if (oc->oc_sell_minseen > oc->oc_sell_maxseen) {
        KN("sellPriceMinimumSeen");
        KN("sellPriceMaximumSeen");
    } else {
        K64("sellPriceMinimumSeen", oc->oc_sell_minseen);
        K64("sellPriceMaximumSeen", oc->oc_sell_maxseen);
    }
    if (oc->oc_buy_minseen > oc->oc_buy_maxseen) {
        KN("buyPriceMinimumSeen");
        KN("buyPriceMaximumSeen");
    } else {
        K64("buyPriceMinimumSeen", oc->oc_buy_minseen);
        K64("buyPriceMaximumSeen", oc->oc_buy_maxseen);
    }
}

static void
put_level_memory(mapseen *ms)
{
    int i;
    static const char *const msalign[] = { 0, "chaotic", "neutral", "lawful" };

    key(level_name(ledger_no(&ms->lev)));
    obj_begin();
    key("level"), v_level(&ms->lev);
    key("features");
    obj_begin();
    KI("fountains", ms->feat.nfount);
    KI("sinks", ms->feat.nsink);
    KI("altars", ms->feat.naltar);
    KI("thrones", ms->feat.nthrone);
    KI("graves", ms->feat.ngrave);
    KI("trees", ms->feat.ntree);
    KI("water", ms->feat.water);
    KI("lava", ms->feat.lava);
    KI("ice", ms->feat.ice);
    KI("shops", ms->feat.nshop);
    KI("temples", ms->feat.ntemple);
    KS("altarAlignment", msalign[ms->feat.msalign & 3]);
    key("shopType");
    if (!ms->feat.shoptype)
        v_null();
    else if (ms->feat.shoptype == SHOPBASE - 1)
        v_str("untended");
    else
        v_str(tbl(LSK_ROOMTYPE, LSK_ROOMTYPE_N, ms->feat.shoptype));
    obj_end();
    key("flags");
    obj_begin();
    KB("notReachable", ms->flags.notreachable);
    KB("forgotten", ms->flags.forgot);
    KB("knownBones", ms->flags.knownbones);
    KB("oracle", ms->flags.oracle);
    KB("sokobanSolved", ms->flags.sokosolved);
    KB("bigRoom", ms->flags.bigroom);
    KB("castle", ms->flags.castle);
    KB("castleTuneKnown", ms->flags.castletune);
    KB("valley", ms->flags.valley);
    KB("sanctum", ms->flags.msanctum);
    KB("ludios", ms->flags.ludios);
    KB("rogueLevel", ms->flags.roguelevel);
    KB("questSummons", ms->flags.quest_summons);
    KB("questing", ms->flags.questing);
    KB("vibratingSquare", ms->flags.vibrating_square);
    obj_end();
    KS("customName", ms->custom);
    key("rooms");
    arr_begin();
    for (i = 0; i < SIZE(ms->msrooms); i++)
        if (ms->msrooms[i].seen || ms->msrooms[i].untended) {
            obj_begin();
            key("room"), v_id("room", i);
            KB("seen", ms->msrooms[i].seen);
            KB("untended", ms->msrooms[i].untended);
            obj_end();
        }
    arr_end();
    key("finalRestingPlaces");
    arr_begin();
    {
        struct cemetery *c;

        for (c = ms->final_resting_place; c; c = c->next) {
            obj_begin();
            KS("who", c->who);
            KS("deathReason", c->how);
            KS("deathDatetime", c->when);
            KC("position", c->frpx, c->frpy);
            KB("known", c->bonesknown);
            obj_end();
        }
    }
    arr_end();
    key("knownBranch");
    if (ms->br)
        v_id("branch", ms->br->id);
    else
        v_null();
    obj_end();
}

static const char *
ext_oracle_key(int j)
{
    static char b[32];

    if (j == 0)
        return "scornful oracle";
    Sprintf(b, "oracle %d", j);
    return b;
}

static void
put_trait_set(const char *k, unsigned long mask)
{
    const struct ls_valkey *t;

    key(k);
    arr_begin();
    for (t = LSK_MIGR_TRAIT; t->key; t++)
        if (mask & (unsigned long) t->value)
            v_str(t->key);
    arr_end();
}

static void
put_prize(const char *k, unsigned oid, int otyp)
{
    char kt[64];

    key(k);
    if (oid)
        v_id("object", oid);
    else
        v_null();
    Sprintf(kt, "%sType", k);
    key(kt);
    if (oid)
        v_str(OBJKEY(otyp));
    else
        v_null();
}

static void
put_lock_attempt(void)
{
    struct xlock_s *x = &gx.xlock;

    key("lockAttempt");
    if (!x->box && !x->door && !x->usedtime) {
        v_null();
        return;
    }
    obj_begin();
    KI("usedTurns", x->usedtime);
    KI("successChance", x->chance);
    KB("magicKey", x->magic_key);
    key("method");
    obj_begin();
    if (x->picktyp == SKELETON_KEY || x->picktyp == LOCK_PICK
        || x->picktyp == CREDIT_CARD) {
        KS("kind", "picking");
        KS("tool", x->picktyp == SKELETON_KEY ? "skeleton key"
                   : x->picktyp == LOCK_PICK ? "lock pick" : "credit card");
    } else {
        KS("kind", "forcing");
        KS("force", x->picktyp ? "blade" : "blunt");
    }
    obj_end();
    key("box"), v_objref(x->box);
    key("door");
    if (x->door)
        v_coord(x->door - &levl[0][0] >= 0
                    ? (int) ((x->door - &levl[0][0]) / ROWNO) : 0,
                (int) ((x->door - &levl[0][0]) % ROWNO));
    else
        v_null();
    obj_end();
}

/* ---- 4.1: the global document ------------------------------------------- */

/* a light source's reference from the global part */
static void
put_light_ref(light_source *ls)
{
    char b[128], id[64];
    const char *part = light_part(ls);

    light_id(ls, id);
    if (!strcmp(part, cur_part))
        Sprintf(b, "#/entities/lightSources/%s", id);
    else
        Sprintf(b, "%s#/entities/lightSources/%s", part, id);
    obj_begin();
    key("$ref");
    v_str(b);
    obj_end();
}

/* a level other than the current one, kept as it was left */
static boolean
inactive_level(int l)
{
    return l != ledger_no(&u.uz) && (svl.level_info[l].flags & LFILE_EXISTS)
           && stored[l].doc;
}

static void
put_global_document(void)
{
    struct obj *o;
    struct monst *m;
    timer_element *t;
    light_source *ls;
    int l;

    cur_part = "global";
    obj_begin();
    KS("format", "nethack-livesnap-global-1");
    KI("schemaVersion", 1);
    key("ruleset");
    obj_begin();
    KS("name", "NetHack"), KS("version", "5.0.0"), KS("variant", "upstream");
    obj_end();
    KS("partId", "global");
    put_identity();
    put_time();
    put_rng();
    put_player();
    put_gameplay_flags();
    key("hero"), put_hero_record();
    put_dungeon_state();
    put_knowledge();
    put_progress();
    key("entities");
    obj_begin();
    key("monsters");
    obj_begin();
    for (m = gm.migrating_mons; m; m = m->nmon)
        put_monster_entry(m);
    obj_end();
    key("objects");
    obj_begin();
    for (o = gi.invent; o; o = o->nobj)
        put_object_tree(o);
    for (o = gm.migrating_objs; o; o = o->nobj)
        put_object_tree(o);
    for (o = gb.billobjs; o; o = o->nobj)
        put_object_tree(o);
    for (m = gm.migrating_mons; m; m = m->nmon)
        for (o = m->minvent; o; o = o->nobj)
            put_object_tree(o);
    for (l = 1; l < MAXLINFO; l++)
        if (inactive_level(l))
            raw_list(stored[l].bills);
    obj_end();
    /* 10.3: every timer, the live ones and then each other level's */
    key("timers");
    obj_begin();
    for (t = gt.timer_base; t; t = t->next)
        put_timer(t);
    for (l = 1; l < MAXLINFO; l++)
        if (inactive_level(l))
            raw_list(stored[l].timers);
    obj_end();
    key("lightSources");
    obj_begin();
    for (ls = gl.light_base; ls; ls = ls->next)
        if (!strcmp(light_part(ls), "global"))
            put_light_source(ls, TRUE);
    obj_end();
    obj_end();
    key("ordering");
    obj_begin();
    key("migratingMonsters");
    arr_begin();
    for (m = gm.migrating_mons; m; m = m->nmon)
        v_id("monster", m->m_id);
    arr_end();
    key("migratingObjects");
    arr_begin();
    for (o = gm.migrating_objs; o; o = o->nobj)
        v_id("object", o->o_id);
    arr_end();
    key("billObjects");
    arr_begin();
    for (o = gb.billobjs; o; o = o->nobj)
        v_id("object", o->o_id);
    for (l = 1; l < MAXLINFO; l++)
        if (inactive_level(l))
            raw_list(stored[l].bill_ids);
    arr_end();
    key("followersInTransit"), arr_begin(), arr_end();
    /* 10.2: the live light list, each by its own part, then each other
       level's list */
    key("lightSources");
    arr_begin();
    for (ls = gl.light_base; ls; ls = ls->next)
        put_light_ref(ls);
    for (l = 1; l < MAXLINFO; l++)
        if (inactive_level(l))
            raw_list(stored[l].light_refs);
    arr_end();
    obj_end();
    key("scheduler");
    obj_begin();
    key("timerQueue");
    arr_begin();
    for (t = gt.timer_base; t; t = t->next)
        v_id("timer", (long) t->tid);
    for (l = 1; l < MAXLINFO; l++)
        if (inactive_level(l))
            raw_list(stored[l].timer_ids);
    arr_end();
    key("extensions"), obj_begin(), obj_end();
    obj_end();
    put_command_context();
    put_history();
    put_static_overlays();
    key("scriptState");
    obj_begin();
    KS("kind", "upstream-5.0.0");
    key("data");
    obj_begin();
    key("callbacks");
    obj_begin();
    key("commandBefore"), arr_begin(), arr_end();
    key("levelEnter"), arr_begin(), arr_end();
    key("levelLeave"), arr_begin(), arr_end();
    key("endTurn"), arr_begin(), arr_end();
    obj_end();
    KB("tutorialTransitionAvailable", TRUE);
    KB("questTextLoaded", ext_quest_text_loaded());
    obj_end();
    obj_end();
    key("extensions"), obj_begin(), obj_end(); /* js/livesnap.js: modules */
    obj_end();
}

static void
put_timer(timer_element *t)
{
    char b[32];

    Sprintf(b, "timer:%lu", t->tid);
    key(b);
    obj_begin();
    KS("id", b);
    K64("deadline", t->timeout);
    KS("kind", valkey(LSK_TIMERKIND, t->kind));
    KS("action", tbl(LSK_TIMER_ACTION, LSK_TIMER_ACTION_N, t->func_index));
    key("target");
    if (t->kind == TIMER_OBJECT) {
        v_objref(t->arg.a_obj);
    } else {
        obj_begin();
        KS("level", level_part);
        KC("position", (int) ((t->arg.a_long >> 16) & 0xffff),
           (int) (t->arg.a_long & 0xffff));
        obj_end();
    }
    key("extensions"), obj_begin(), obj_end();
    obj_end();
}

/* ---- the presentation part ---------------------------------------------- */

/* A square of the map window: a RememberedGlyph, or a square of the box
   drawn around an engulfed hero. */
static void
put_drawn_glyph(int glyph)
{
    if (!glyph_is_swallow(glyph)) {
        put_remembered_glyph(glyph);
        return;
    }
    obj_begin();
    KS("kind", "swallow");
    KS("species", MONKEY((glyph - GLYPH_SWALLOW_OFF) >> 3));
    KS("symbol", tbl(LSK_MAPSYM, LSK_MAPSYM_N,
                     S_sw_tl + glyph_to_swallow(glyph)));
    obj_end();
}

static void
put_presentation(void)
{
    coordxy x, y;
    long shown;

    obj_begin();
    KS("format", "nethack-livesnap-presentation-1");
    KI("schemaVersion", 1);
    KS("partId", "presentation");
    key("terminal");
    obj_begin();
    KI("columns", 80), KI("rows", 24);
    obj_end();
    key("messageWindow");
    obj_begin();
    key("currentMessages");
    arr_begin();
    if (ttyDisplay->toplin != TOPLINE_EMPTY)
        v_str(ext_message_window_text());
    arr_end();
    KB("requiresAcknowledgement", ttyDisplay->toplin == TOPLINE_NEED_MORE);
    key("stagedMessages");
    arr_begin();
    if (*gt.toplines)
        v_str(gt.toplines);
    arr_end();
    obj_end();
    key("displayOptions");
    obj_begin();
    KS("primarySymbolSet", gs.symset[PRIMARYSET].name);
    obj_end();
    key("drawnGlyphs");
    arr_begin();
    for (y = 0; y < ROWNO; y++)
        for (x = 1; x < COLNO; x++)
            if (gg.gbuf[y][x].glyphinfo.glyph != levl[x][y].glyph) {
                obj_begin();
                KI("x", x), KI("y", y);
                key("glyph"), put_drawn_glyph(gg.gbuf[y][x].glyphinfo.glyph);
                obj_end();
            }
    arr_end();
    /* the turn the status line shows, when a run's last step left it
       behind (moveloop() skips the time update while running) */
    shown = gb.blstats[gn.now_or_before_idx][BL_TIME].a.a_long;
    if (flags.time && shown != svm.moves)
        K64("statusTimeShown", shown);
    obj_end();
}

/* ---- other levels: their documents as they were left ------------------- */

/* A level's document is written when the hero leaves it (goto_level(),
   before savelev()); its level file keeps it unchanged until he returns
   (livesnap.h). */
struct stored_level stored[MAXLINFO];

static char *
take_output(size_t from)
{
    char *s = dupstr(out + from);

    olen = from;
    out[olen] = 0;
    return s;
}

static void
put_room_order(void)
{
    int i;

    arr_begin();
    for (i = 0; i < svn.nroom; i++)
        v_id("room", room_index(&svr.rooms[i]));
    for (i = 0; i < gn.nsubroom; i++)
        v_id("room", room_index(&gs.subrooms[i]));
    arr_end();
}

extern boolean ext_timer_is_local(timer_element *);   /* timeout.c */

/* Keep the level in memory (u.uz) as its file will have it: its document,
   and the timers, light sources and bill objects savelev() takes into the
   file, which the global part lists (with references into the level). */
static void
capture_level(long moves)
{
    int l = ledger_no(&u.uz);
    struct stored_level *sl = &stored[l];
    timer_element *t;
    light_source *ls;
    struct obj *o;
    size_t start;

    if (l <= 0 || l >= MAXLINFO)
        return;
    free(sl->doc), free(sl->room_order), free(sl->timers), free(sl->timer_ids);
    free(sl->light_refs), free(sl->bills), free(sl->bill_ids);
    Sprintf(level_part, "level:%d", l);
    leaving = TRUE, level_moves = moves;
    start = olen;
    cur_part = level_part;
    jdepth = 0, need_comma[0] = 0, after_key = FALSE;
    put_level_document();
    sl->doc = take_output(start);
    need_comma[0] = 0;
    put_room_order();
    sl->room_order = take_output(start);
    cur_part = "global";
    need_comma[0] = 0;
    for (t = gt.timer_base; t; t = t->next)
        if (ext_timer_is_local(t))
            put_timer(t);
    sl->timers = take_output(start);
    need_comma[0] = 0;
    for (t = gt.timer_base; t; t = t->next)
        if (ext_timer_is_local(t))
            v_id("timer", (long) t->tid);
    sl->timer_ids = take_output(start);
    need_comma[0] = 0;
    for (ls = gl.light_base; ls; ls = ls->next)
        if (!strcmp(light_part(ls), level_part))
            put_light_ref(ls);
    sl->light_refs = take_output(start);
    need_comma[0] = 0;
    for (o = gb.billobjs; o; o = o->nobj)
        put_object_tree(o);
    sl->bills = take_output(start);
    need_comma[0] = 0;
    for (o = gb.billobjs; o; o = o->nobj)
        v_id("object", o->o_id);
    sl->bill_ids = take_output(start);
    sl->ledger = l;
    leaving = FALSE;
}

/* livesnap-import.c: an imported level, as its file will have it */
void
ext_livesnap_capture_level(long moves)
{
    capture_level(moves);
}

/* goto_level(): keep the level being left, as savelev() will write it:
   without the dead monsters and deleted objects it purges first, and with
   its priests' temple-entry moves forgotten */
void
ext_livesnap_leave_level(void)
{
    struct monst *m;

    if (iflags.purge_monsters)
        dmonsfree();
    if (go.objs_deleted)
        dobjsfree();
    for (m = fmon; m; m = m->nmon)
        if (m->ispriest)
            forget_temple_entry(m);
    capture_level(svm.moves);
}

/* savemon() writes a pet's drop and hunger moves relative to the current
   move, so a level read back later has them that much later */
void
ext_livesnap_shift_pet_times(long delta)
{
    struct monst *m;

    for (m = fmon; m; m = m->nmon)
        if (has_edog(m)) {
            EDOG(m)->droptime += delta;
            EDOG(m)->hungrytime += delta;
        }
}

/* a stair's or trap's destination, absolute against level 'from' (as the
   save file's relative dlevel was made absolute), made absolute against
   level 'to' instead */
static void
rebase_level(d_level *dest, d_level *from, d_level *to)
{
    if (dest->dnum == from->dnum)
        dest->dlevel -= from->dlevel;
    if (dest->dnum == to->dnum)
        dest->dlevel += to->dlevel;
}

/* the stairs and traps of the level in memory, rebased */
static void
rebase_destinations(d_level *from, d_level *to)
{
    stairway *st;
    struct trap *t;

    for (st = gs.stairs; st; st = st->next)
        rebase_level(&st->tolev, from, to);
    for (t = gf.ftrap; t; t = t->ntrap)
        rebase_level(&t->dst, from, to);
}

/* restore.c: a level of a save file, as it is written to its own file.
   getlev read it while the hero stood elsewhere: its destinations are
   based on the hero's level and its shops have no resident. Both are
   right for this level during the capture and put back for savelev. */
void
ext_livesnap_restored_level(xint8 ledger)
{
    d_level here = u.uz, there;
    struct monst *shk;

    there.dnum = ledger_to_dnum(ledger);
    there.dlevel = ledger_to_dlev(ledger);
    rebase_destinations(&here, &there);
    ext_livesnap_shift_pet_times(svo.omoves - svm.moves);
    u.uz = there;
    for (shk = fmon; shk; shk = shk->nmon)
        if (shk->isshk)
            set_residency(shk, FALSE);
    capture_level(svo.omoves);
    for (shk = fmon; shk; shk = shk->nmon)
        if (shk->isshk)
            set_residency(shk, TRUE);
    u.uz = here;
    ext_livesnap_shift_pet_times(svm.moves - svo.omoves);
    rebase_destinations(&there, &here);
}

/* ---- the bundle --------------------------------------------------------- */

EMSCRIPTEN_KEEPALIVE const char *
ext_livesnap_export(void)
{
    int l, cur = ledger_no(&u.uz);
    char b[64];

    olen = 0;
    raw("");
    jdepth = 0, need_comma[0] = 0, after_key = FALSE;
    Sprintf(level_part, "level:%d", cur);
    obj_begin();
    KS("format", "nethack-livesnap-bundle-1");
    KI("schemaVersion", 1);
    key("manifest");
    obj_begin();
    KS("format", "nethack-livesnap-manifest-1");
    KI("schemaVersion", 1);
    KS("profile", "continuous");
    key("ruleset");
    obj_begin();
    KS("name", "NetHack"), KS("version", "5.0.0"), KS("variant", "upstream");
    obj_end();
    KS("gameId", "game:teleport");
    K64("generation", svm.moves);
    key("checkpoint");
    obj_begin();
    KS("kind", "top-level-command-boundary");
    K64("moves", svm.moves);
    K64("inputSequence", svm.moves);
    K64("turnSequence", svm.moves);
    obj_end();
    KS("currentLevel", level_part);
    key("global");
    obj_begin();
    KS("partId", "global"), KS("format", "nethack-livesnap-global-1");
    obj_end();
    key("levels");
    arr_begin();
    for (l = 1; l < MAXLINFO; l++) {
        if (l != cur && !((svl.level_info[l].flags & LFILE_EXISTS)
                          && stored[l].doc))
            continue;
        Sprintf(b, "level:%d", l);
        obj_begin();
        KS("levelId", b);
        key("part");
        obj_begin();
        KS("partId", b), KS("format", "nethack-livesnap-level-1");
        obj_end();
        key("roomOrder");
        if (l == cur) {
            put_room_order();
        } else {
            value_sep();
            raw(stored[l].room_order);
        }
        obj_end();
    }
    arr_end();
    key("presentation");
    obj_begin();
    KS("partId", "presentation");
    KS("format", "nethack-livesnap-presentation-1");
    obj_end();
    key("requirements"), arr_begin(), arr_end(); /* js/livesnap.js */
    key("extensions"), obj_begin(), obj_end();
    obj_end();
    key("parts");
    obj_begin();
    key("global");
    put_global_document();
    cur_part = level_part;
    key(level_part);
    put_level_document();
    for (l = 1; l < MAXLINFO; l++)
        if (l != cur && (svl.level_info[l].flags & LFILE_EXISTS)
            && stored[l].doc) {
            Sprintf(b, "level:%d", l);
            key(b);
            value_sep();
            raw(stored[l].doc);
        }
    key("presentation");
    put_presentation();
    obj_end();
    obj_end();
    return out;
}

/* ---- process facts and statics ------------------------------------------ */

/* Function statics a record carries.  The JS build keeps them at file
   scope, here, and each site names its own (eat.c: `#define ate_brains
   ext_ate_brains`, and so on). */
long ext_ate_brains, ext_pickmovetime, ext_msgmv, ext_do_not_annoy;
long ext_align_oldmoves;       /* makemon.c align_shift() */
s_level *ext_align_lev;
unsigned ext_save_hs;
boolean ext_saved_hs, ext_clockwise, ext_whatdoes_once;
int ext_mvl_change;
extern const char *ext_wish_history(int); /* zap.c */

static struct ext_statics statics;

/* the last message kinds (iflags.last_msg, enum plnmsg_types) */
static const char *const msg_kinds[] = {
    "none", "one item here", "tower of flame", "caught in explosion",
    "enveloped in gas", "object glows", "object name only", "okay do not die",
    "back on ground", "growl", "hide under", "monster removes item",
    "not a specific message"
};

/* Sections 12.1 and 12.2's process facts, from where NetHack keeps them. */
static struct ext_statics *
ext_statics(void)
{
    struct ext_statics *st = &statics;
    struct WinDesc *cw = wins[WIN_MESSAGE];
    const char *w;

    st->mkobj_trap_warnings = gm.mkot_trap_warn_count;
    st->last_boulder_oid = gb.bldrpush_oid;
    st->last_boulder_move = gb.bldrpushtime;
    st->noise_move = gn.noisetime, st->noise_far = gf.far_noise;
    st->wail_move = gw.wailmsg;
    st->shk_follow_move = gf.followmsg;
    st->pick_complaint_move = ext_pickmovetime;
    st->returning_weapon_move = ext_do_not_annoy;
    st->siege_move = ext_msgmv;
    st->cannibal_move = ext_ate_brains;
    st->deferred_decor = iflags.defer_decor;
    st->last_decor = iflags.prev_decor;
    st->whatdoes_intro = ext_whatdoes_once;
    /* get_lua_version() fills gl.lua_ver the first time #version runs */
    st->version_initialized = gl.lua_ver[0] != 0;
    st->simple_options_help = gs.simple_options_help;
    st->cleaver_clockwise = ext_clockwise;
    st->saved_hunger_category = ext_saved_hs ? (int) ext_save_hs : -1;
    st->unsafe_wait_count = gd.did_nothing_flag;
    st->unsafe_search_count = ga.already_found_flag;
    /* ^P's cursor (maxcol) behind the next history slot (maxrow) */
    st->msg_recall_offset = (cw && cw->rows)
                                ? (cw->maxrow - cw->maxcol + cw->rows) % cw->rows
                                : 0;
    st->last_msg_kind = (iflags.last_msg >= 0
                         && iflags.last_msg < SIZE(msg_kinds))
                            ? msg_kinds[iflags.last_msg] : "none";
    st->last_hider = gl.last_hider;
    st->warn_artifact_count = gw.warn_obj_cnt;
    st->autoselect_hint1 = ga.A_first_hint;
    st->autoselect_hint2 = ga.A_second_hint;
    st->delayed_shape = ext_mvl_change;
    for (st->nwishes = 0; st->nwishes < SIZE(st->wishes)
                          && (w = ext_wish_history(st->nwishes)) != 0;
         st->nwishes++)
        Strcpy(st->wishes[st->nwishes], w);
    return st;
}

static unsigned long long
ext_game_seed(void)
{
    const char *s = getenv("NETHACK_SEED");

    return s ? strtoull(s, (char **) 0, 10) : 0ULL;
}

static boolean
ext_plane_bubble_up(void)
{
    return FALSE;
}


/* the text visible in the message window: its rows 0..cury from the
   screen, trailing blanks dropped, joined by newlines (FIELDS.md
   "Presentation and the top line") */
static const char *
ext_message_window_text(void)
{
    static char b[24 * (COLNO + 1) + 1];
    struct WinDesc *cw = wins[WIN_MESSAGE];
    int r, c, len, n = 0, last = cw ? cw->cury : 0;

    for (r = 0; r <= last && r < 24; r++) {
        for (len = 80; len > 0 && nomux_buf[r][len - 1].ch == ' '; len--)
            continue;
        if (r)
            b[n++] = '\n';
        for (c = 0; c < len; c++)
            b[n++] = nomux_buf[r][c].ch;
    }
    b[n] = 0;
    return b;
}

/* ---- Phase II extensions in a record (FIELDS.md 4.1.1) ------------------- */

extern int ext_description_at(int, int *, int *, const char **, int *, int *);
extern const struct symparse loadsyms[];

/* ai.mazesofmenace.phase2.map-descriptions.v1 on this level */
void
ext_put_level_extensions(void)
{
    int i, x, y, sym, color;
    const char *text;

    if (!ext_description_at(0, &x, &y, &text, &sym, &color))
        return;
    key("ai.mazesofmenace.phase2.map-descriptions.v1");
    obj_begin();
    key("descriptions");
    arr_begin();
    for (i = 0; ext_description_at(i, &x, &y, &text, &sym, &color); i++) {
        obj_begin();
        KC("position", x, y);
        KS("text", text);
        if (sym < 0) {
            char g[2];

            g[0] = (char) -sym, g[1] = 0;
            KS("glyph", g);
        } else if (sym > 0) {
            int k;

            for (k = 0; loadsyms[k].range; k++)
                if (loadsyms[k].range == SYM_PCHAR
                    && loadsyms[k].idx == sym - 1) {
                    KS("glyph", loadsyms[k].name);
                    break;
                }
        }
        if (color != NO_COLOR)
            KS("color", c_obj_colors[color]);
        obj_end();
    }
    arr_end();
    obj_end();
}

/* The types the enabled modules added, for the global part's
   ai.mazesofmenace.phase2.modules.v1 extension: {objectTypes, monsterTypes,
   artifactTypes}, each in registration order.  js/livesnap.js adds the
   modules themselves and their saved state, which the JavaScript host
   knows, and the manifest's requirements. */
EMSCRIPTEN_KEEPALIVE const char *
ext_livesnap_types(void)
{
    int i, t;

    olen = 0;
    raw("");
    jdepth = 0, need_comma[0] = 0, after_key = FALSE;
    obj_begin();
    key("objectTypes");
    arr_begin();
    for (i = 0; (t = ext_added_type(0, i)) >= 0; i++) {
        obj_begin();
        KS("key", ext_object_key(t));
        KS("like", tbl(LSK_OBJECT, LSK_OBJECT_N, ext_like_otyp(t)));
        obj_end();
    }
    arr_end();
    key("monsterTypes");
    arr_begin();
    for (i = 0; (t = ext_added_type(1, i)) >= 0; i++) {
        obj_begin();
        KS("key", ext_monster_key(t));
        KS("like", tbl(LSK_MONSTER, LSK_MONSTER_N, ext_like_mndx(t)));
        obj_end();
    }
    arr_end();
    key("artifactTypes");
    arr_begin();
    for (i = 0; (t = ext_added_type(2, i)) >= 0; i++) {
        obj_begin();
        KS("key", ext_artifact_key(t));
        obj_end();
    }
    arr_end();
    obj_end();
    return out;
}
