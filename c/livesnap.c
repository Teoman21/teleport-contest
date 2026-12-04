/* livesnap.c — Livesnap portable saves (phase2/state/FIELDS.md).
 *
 * A Livesnap record is the whole game at a command boundary, described by
 * meaning rather than by memory layout: the global part (hero, dungeon,
 * knowledge, RNG streams, command context, message history ...), one part
 * per generated level (map, rooms, monsters, objects, traps ...), and the
 * presentation part (what the message window and map show).
 *
 * livesnap_export() writes the "game" bundle of a record as JSON text,
 * reading NetHack's own structures; FIELDS.md names each wire field and the
 * C member it comes from, and the comments below cite its sections.  Keys
 * of the ruleset (object, monster, property, skill names ...) come from
 * livesnap-tables.{h,c}, generated from the kit's registry.  The current
 * level is read live; every other level is written when the hero leaves it
 * (goto_level() calls livesnap_leave_level() before savelev()), as its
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
struct livesnap_statics {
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
static const char *oracle_key(int);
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
static unsigned long long game_seed(void);
static boolean plane_bubble_up(void);
extern boolean livesnap_quest_text_loaded(void);   /* questpgr.c */
static const char *message_window_text(void);
static struct livesnap_statics *livesnap_statics(void);
extern long livesnap_align_oldmoves;
extern s_level *livesnap_align_lev;
extern int livesnap_worm_segments(int, coord *, int, long *);  /* worm.c */
extern int livesnap_oracle_index(int);                         /* rumors.c */
extern NhRegion *livesnap_region(int);                       /* region.c */
extern int ext_like_otyp(int);                 /* ext.c */
static void put_map_descriptions(void);
extern int ext_like_mndx(int), ext_added_type(int, int); /* ext.c */

/* ---- JSON writing ------------------------------------------------------ */

static char *out;
static size_t olen, ocap;
static int jdepth;
static unsigned char need_comma[128];
static boolean after_key;

static void
emit(const char *s)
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
emit_separator(void)
{
    if (after_key) {
        after_key = FALSE;
        return;
    }
    if (need_comma[jdepth])
        emit(",");
    need_comma[jdepth] = 1;
}

static void
emit_string(const char *s)
{
    char b[8];

    emit("\"");
    for (; *s; s++) {
        unsigned char c = (unsigned char) *s;

        if (c == '"' || c == '\\') {
            b[0] = '\\', b[1] = c, b[2] = 0;
        } else if (c < 0x20) {
            Sprintf(b, "\\u%04x", c);
        } else {
            b[0] = c, b[1] = 0;
        }
        emit(b);
    }
    emit("\"");
}

static void
key(const char *k)
{
    emit_separator();
    emit_string(k);
    emit(":");
    after_key = TRUE;
}

static void
begin_map(void)
{
    emit_separator();
    emit("{");
    need_comma[++jdepth] = 0;
}

static void
end_map(void)
{
    emit("}");
    jdepth--;
}

static void
begin_list(void)
{
    emit_separator();
    emit("[");
    need_comma[++jdepth] = 0;
}

static void
end_list(void)
{
    emit("]");
    jdepth--;
}

static void
value_int(long v)
{
    char b[32];

    emit_separator();
    Sprintf(b, "%ld", v);
    emit(b);
}

/* int64 fields are decimal strings */
static void
value_int64(long long v)
{
    char b[32];

    emit_separator();
    Sprintf(b, "\"%lld\"", v);
    emit(b);
}

static void
v_u64hex(unsigned long long v)
{
    char b[32];

    emit_separator();
    Sprintf(b, "\"%016llx\"", v);
    emit(b);
}

static void
value_str(const char *s)
{
    emit_separator();
    if (s)
        emit_string(s);
    else
        emit("null");
}

static void
value_bool(boolean b)
{
    emit_separator();
    emit(b ? "true" : "false");
}

static void
value_null(void)
{
    emit_separator();
    emit("null");
}

static void
value_coord(int x, int y)
{
    begin_list();
    value_int(x);
    value_int(y);
    end_list();
}

#define field_int(k, v) (key(k), value_int((long) (v)))
#define field_int64(k, v) (key(k), value_int64((long long) (v)))
#define field_str(k, v) (key(k), value_str(v))
#define field_bool(k, v) (key(k), value_bool((v) ? TRUE : FALSE))
#define field_null(k) (key(k), value_null())
#define field_coord(k, x, y) (key(k), value_coord((x), (y)))

/* "<prefix>:<n>" */
static void
value_id(const char *prefix, long n)
{
    char b[64];

    Sprintf(b, "%s:%ld", prefix, n);
    value_str(b);
}

/* { "$ref": "#/entities/<kind>/<prefix>:<n>" } within the part */
static void
value_ref(const char *kind, const char *prefix, long n)
{
    char b[96];

    Sprintf(b, "#/entities/%s/%s:%ld", kind, prefix, n);
    begin_map();
    key("$ref");
    value_str(b);
    end_map();
}

/* a ruleset key from a table, or null out of range */
static const char *
table_entry(const char *const *t, int n, int i)
{
    return (i >= 0 && i < n) ? t[i] : 0;
}

#define object_key(otyp) ls_object_key(otyp)
#define monster_key(mndx) ls_monster_key(mndx)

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

    return k ? k : table_entry(LSK_OBJECT, LSK_OBJECT_N, otyp);
}

static const char *
ls_monster_key(int mndx)
{
    const char *k = ext_monster_key(mndx);

    return k ? k : table_entry(LSK_MONSTER, LSK_MONSTER_N, mndx);
}

static const char *
ls_artifact_key(int a)
{
    const char *k = ext_artifact_key(a);

    return k ? k : table_entry(LSK_ARTIFACT, LSK_ARTIFACT_N, a);
}

static const char *
alignment_key(aligntyp a)
{
    return valkey(LSK_ALIGNMENT, (long) a);
}

/* level:<ledger> */
static void
value_level(d_level *lev)
{
    if (!lev || lev->dlevel <= 0)
        value_null();
    else
        value_id("level", ledger_no(lev));
}

/* ---- 4.2-4.5: identity, time, RNG, player ----------------------------- */

extern isaac64_ctx *livesnap_rng_context(int which);   /* rnd.c: 0 core, 1 disp */
extern long livesnap_branch_count(void);                /* dungeon.c */

static void
put_identity(void)
{
    key("identity");
    begin_map();
    field_str("gameId", "game:teleport");
    field_int64("nextEntity", svc.context.ident);
    field_int64("nextTimer", svt.timer_id);
    field_int64("nextLightSource", svc.context.ident);
    field_int64("nextDungeonBranch", livesnap_branch_count());
    field_int64("heroSequence", gh.hero_seq);
    end_map();
}

static void
put_time(void)
{
    struct tm *t;
    time_t utc = ubirthday;
    char b[32];

    key("time");
    begin_map();
    field_int64("moves", svm.moves);
    field_int64("turnSequence", svm.moves);
    field_int64("elapsedSimulationSeconds", 0);
    t = gmtime(&utc);
    Sprintf(b, "%04d-%02d-%02dT%02d:%02d:%02dZ", t->tm_year + 1900,
            t->tm_mon + 1, t->tm_mday, t->tm_hour, t->tm_min, t->tm_sec);
    field_str("birthDatetime", b);
    field_int64("realTimeSeconds", 0);
    end_map();
}

static void
put_rng_stream(const char *name, isaac64_ctx *c)
{
    int i;

    key(name);
    begin_map();
    field_str("algorithm", "isaac64");
    field_int("algorithmVersion", 1);
    field_str("wordEncoding", "u64-lower-hex-16");
    key("accumulator"), v_u64hex(c->a);
    key("lastResult"), v_u64hex(c->b);
    key("counter"), v_u64hex(c->c);
    field_int("remaining", c->n);
    key("memory");
    begin_list();
    for (i = 0; i < ISAAC64_SZ; i++)
        v_u64hex(c->m[i]);
    end_list();
    key("results");
    begin_list();
    for (i = 0; i < ISAAC64_SZ; i++)
        v_u64hex(c->r[i]);
    end_list();
    end_map();
}

extern void livesnap_fresh_rng(isaac64_ctx *);   /* rnd.c: seeded, untouched */

static void
put_rng(void)
{
    isaac64_ctx fresh;

    key("rng");
    begin_map();
    put_rng_stream("core", livesnap_rng_context(0));
    put_rng_stream("display", livesnap_rng_context(1));
    livesnap_fresh_rng(&fresh);
    put_rng_stream("lua", &fresh);
    end_map();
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
    begin_map();
    field_str("name", svp.plname);
    field_str("role", table_entry(LSK_ROLE, LSK_ROLE_N, flags.initrole));
    field_str("race", table_entry(LSK_RACE, LSK_RACE_N, flags.initrace));
    field_str("gender", gender_key(flags.female));
    field_str("initialGender", gender_key(flags.initgend));
    field_str("alignment", alignment_key(aligns[flags.initalign].value));
    field_str("characterCode", svp.pl_character);
    key("preferredPet");
    switch (gp.preferred_pet) {
    case 'd':
        value_str("little dog");
        break;
    case 'c':
        value_str("kitten");
        break;
    case 'h':
        value_str("pony");
        break;
    default:
        value_null();
    }
    field_str("dogName", gd.dogname);
    field_str("catName", gc.catname);
    field_str("horseName", gh.horsename);
    field_str("fruitName", svp.pl_fruit);
    Sprintf(seed, "%llu", (unsigned long long) game_seed());
    field_str("gameSeed", seed);
    end_map();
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
    begin_list();
    for (; *classes; classes++)
        value_str(table_entry(LSK_OBJCLASS, LSK_OBJCLASS_N, (int) *classes));
    end_list();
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

    begin_map();
    field_str("key", key2txt(k, spelled));
    field_str("command", command);
    end_map();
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

    key("autopickupExceptions"), begin_list();
    for (ape = ga.apelist; ape; ape = ape->next) {
        begin_map();
        field_str("pattern", ape->pattern);
        field_str("action", ape->grab ? "always pick up" : "never pick up");
        end_map();
    }
    end_list();
    key("messageRules"), begin_list();
    for (mt = gp.plinemsg_types; mt; mt = mt->next) {
        begin_map();
        field_str("pattern", mt->pattern);
        field_str("action", message_action(mt->msgtype));
        end_map();
    }
    end_list();
    key("commandBindings"), begin_list();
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
    end_list();
    key("commandAutocompletions"), begin_list();
    for (ec = extcmdlist; ec->ef_txt; ec++)
        if (ec->flags & AUTOCOMP_ADJ) {
            begin_map();
            field_str("command", ec->ef_txt);
            field_bool("enabled", (ec->flags & AUTOCOMPLETE) != 0);
            end_map();
        }
    end_list();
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
    begin_map();
    field_bool("acoustics", flags.acoustics);
    field_bool("autoDig", flags.autodig);
    field_bool("autoQuiver", flags.autoquiver);
    field_bool("autoOpen", flags.autoopen);
    field_bool("beginner", flags.beginner);
    field_bool("mailEnabled", flags.biff);
    field_bool("bonesEnabled", flags.bones);
    field_bool("confirmTameAttack", flags.confirm);
    field_bool("debugMode", flags.debug);
    field_bool("exploreMode", flags.explore);
    field_bool("helpEnabled", flags.help);
    field_bool("tipsEnabled", flags.tips);
    field_bool("tutorialEnabled", flags.tutorial);
    field_bool("ignoreInterrupts", flags.ignintr);
    field_bool("insuranceCheckpoint", flags.ins_chkpt);
    field_bool("constantInventoryLetters", flags.invlet_constant);
    field_bool("mentionDecor", flags.mention_decor);
    field_bool("mentionWalls", flags.mention_walls);
    field_bool("timedDelay", flags.nap);
    field_bool("pickupDropped", !flags.nopick_dropped);
    field_bool("pickup", flags.pickup);
    field_bool("pickupStolen", flags.pickup_stolen);
    field_bool("pickupThrown", flags.pickup_thrown);
    field_bool("pushOldWeapon", flags.pushweapon);
    field_bool("quickFarsight", flags.quick_farsight);
    field_bool("restOnSpace", flags.rest_on_space);
    field_bool("safePet", flags.safe_dog);
    field_bool("safeWait", flags.safe_wait);
    field_bool("commandAssistance", iflags.cmdassist);
    field_bool("fireAssist", iflags.fireassist);
    field_bool("autoDescribe", iflags.autodescribe);
    field_bool("statusUpdates", iflags.status_updates);
    field_bool("armorStatus", flags.armorstatus);
    field_bool("darkRoom", flags.dark_room);
    field_bool("goldUsesUnknownClass", flags.goldX);
    field_bool("implicitUncursed", flags.implicit_uncursed);
    field_bool("litCorridor", flags.lit_corridor);
    field_bool("showOwnScores", flags.end_own);
    field_bool("showExperience", flags.showexp);
    field_bool("showScore", flags.showscore);
    field_bool("showVersion", flags.showvers);
    field_bool("silentBell", flags.silent);
    field_bool("sortInventory", flags.sortpack);
    field_bool("sparkleEffects", flags.sparkle);
    field_bool("standoutMore", flags.standout);
    field_bool("terrainStatus", flags.terrainstatus);
    field_bool("showTime", flags.time);
    field_bool("tombstone", flags.tombstone);
    field_bool("verboseCombat", flags.verbose);
    field_bool("weaponStatus", flags.weaponstatus);
    field_bool("showHeroAsRace", flags.showrace);
    field_bool("travelCommandEnabled", flags.travelcmd);
    field_bool("fruitCreated", flags.made_fruit);
    field_bool("accessibleMessages", a11y.accessiblemsg);
    field_bool("combineMetaEscape", iflags.altmeta);
    field_bool("eightBitInput", iflags.wc_eight_bit_input);
    field_bool("extendedCommandMenu", iflags.extmenu);
    field_bool("inventorySelectionMenus", iflags.force_invmenu);
    field_bool("locationCommandMenu", iflags.herecmd_menu);
    field_bool("queryMenus", iflags.query_menu);
    field_bool("popupDialogs", iflags.wc_popup_dialog);
    field_bool("showDamageMessages", iflags.showdamage);
    field_bool("showPriceQuotes", iflags.pricequotes);
    field_bool("announceMonsterSpots", a11y.mon_notices);
    field_bool("announceMonsterMovement", a11y.mon_movement);
    field_bool("announceMapChanges", a11y.glyph_updates);
    field_int64("paranoidConfirmations", flags.paranoia_bits);
    field_int64("versionComponents", flags.versinfo);
    field_int64("autoUnlockActions", flags.autounlock);
    field_int("pileLimit", flags.pile_limit);
    field_int("scoreListTop", flags.end_top);
    field_int("scoreListAround", flags.end_around);
    field_int("messageHistoryLimit", iflags.msg_history);
    field_str("pickupBurden", table_entry(LSK_BURDEN, LSK_BURDEN_N, flags.pickup_burden));
    field_str("vanquishedSort", LSK_VANQSORT[flags.vanq_sortmode]);
    field_str("selectedPantheon", table_entry(LSK_PANTHEON, LSK_PANTHEON_N, flags.pantheon));
    if (flags.suppress_alert)
        Sprintf(b, "%lu.%lu.%lu", (flags.suppress_alert >> 24) & 0xff,
                (flags.suppress_alert >> 16) & 0xff,
                (flags.suppress_alert >> 8) & 0xff);
    else
        b[0] = 0;
    field_str("suppressAlertsBefore", b);
    field_str("discoverySort", LSK_DISCOSORT[flags.discosort == 's' ? 1
                                     : flags.discosort == 'c' ? 2
                                     : flags.discosort == 'a' ? 3 : 0]);
    field_str("lootSort", LSK_LOOTSORT[flags.sortloot == 'l' ? 1
                               : flags.sortloot == 'f' ? 2 : 0]);
    class_list("inventoryClassOrder", flags.inv_order);
    class_list("pickupClasses", flags.pickup_types);
    field_str("menuStyle", table_entry(LSK_MENUSTYLE, LSK_MENUSTYLE_N, flags.menu_style));
    field_str("lootLetterStyle", LSK_LOOTABC[flags.lootabc ? 1 : 0]);
    field_str("runDisplayMode", table_entry(LSK_RUNMODE, LSK_RUNMODE_N, flags.runmode));
    field_str("directionKeyLayout",
       !iflags.num_pad ? (gc.Cmd.swap_yz ? "vi with y-z swap" : "vi")
                       : layouts[1 + (iflags.num_pad_mode & 3)]);
    field_str("menuInvertBehavior",
       iflags.menuinvertmode == 1 ? "skip protected rows when selecting"
       : iflags.menuinvertmode == 2 ? "never toggle protected rows"
       : "toggle every row");
    field_str("previousMessageDisplay",
       iflags.prevmsg_window == 'c' ? "combination"
       : iflags.prevmsg_window == 'f' ? "full history"
       : iflags.prevmsg_window == 'r' ? "reversed history"
       : "single message");
    key("disclosurePolicy");
    begin_map();
    field_str("inventory", disclosure(flags.end_disclose[0]));
    field_str("attributes", disclosure(flags.end_disclose[1]));
    field_str("vanquished", disclosure(flags.end_disclose[2]));
    field_str("genocided", disclosure(flags.end_disclose[3]));
    field_str("conduct", disclosure(flags.end_disclose[4]));
    field_str("overview", disclosure(flags.end_disclose[5]));
    end_map();
    put_rule_lists();
    end_map();
}

/* ---- RememberedGlyph (section 5.1, 8.2) --------------------------------- */

static const char *const wall_sets[] = { "main", "Mines", "Gehennom",
                                         "Fort Ludios", "Sokoban" };

static void
put_remembered_glyph(int glyph)
{
    begin_map();
    if (glyph == NO_GLYPH || glyph_is_unexplored(glyph)) {
        field_str("kind", "unexplored");
    } else if (glyph_is_nothing(glyph)) {
        field_str("kind", "nothing");
    } else if (glyph_is_invisible(glyph)) {
        field_str("kind", "invisible monster");
    } else if (glyph_is_warning(glyph)) {
        field_str("kind", "warning");
        field_int("level", glyph_to_warning(glyph));
    } else if (glyph_is_trap(glyph)) {
        field_str("kind", "trap");
        field_str("trap", table_entry(LSK_TRAP, LSK_TRAP_N, glyph_to_trap(glyph)));
    } else if (glyph_is_cmap(glyph)) {
        int cmap = glyph_to_cmap(glyph);

        field_str("kind", "terrain");
        field_str("symbol", table_entry(LSK_MAPSYM, LSK_MAPSYM_N, cmap));
        if (glyph >= GLYPH_CMAP_MAIN_OFF && glyph < GLYPH_CMAP_A_OFF)
            field_str("wallSet", wall_sets[(glyph - GLYPH_CMAP_MAIN_OFF)
                                    / (S_trwall - S_vwall + 1)]);
        if (glyph_is_cmap_altar(glyph)) {
            static const char *const altars[] = {
                "unaligned", "chaotic", "neutral", "lawful", 0
            };
            const char *a = altars[glyph - GLYPH_ALTAR_OFF];

            if (a)
                field_str("altarAlignment", a);
        }
    } else if (glyph_is_monster(glyph)) {
        int mndx = glyph_to_mon(glyph);

        field_str("kind", "monster");
        field_str("species", monster_key(mndx));
        field_str("gender", (glyph_is_normal_female_monster(glyph)
                      || glyph_is_female_pet(glyph)
                      || glyph_is_ridden_female_monster(glyph)
                      || glyph_is_detected_female_monster(glyph))
                         ? "female" : "male");
        field_str("presentation", glyph_is_pet(glyph) ? "pet"
                           : glyph_is_ridden_monster(glyph) ? "ridden"
                           : glyph_is_detected_monster(glyph) ? "detected"
                           : "normal");
    } else if (glyph_is_body(glyph) || glyph_is_statue(glyph)
               || glyph_is_object(glyph)) {
        field_str("kind", "object");
        field_bool("pileTop", glyph >= GLYPH_PILETOP_OFF && glyph < GLYPH_UNEXPLORED_OFF);
        key("detail");
        begin_map();
        if (glyph_is_body(glyph)) {
            field_str("kind", "corpse");
            field_str("species", monster_key(glyph_to_body_corpsenm(glyph)));
        } else if (glyph_is_statue(glyph)) {
            field_str("kind", "statue");
            field_str("species", monster_key(glyph_to_statue_corpsenm(glyph)));
            field_str("gender", (glyph_is_fem_statue(glyph)
                          || glyph_is_fem_statue_piletop(glyph))
                             ? "female" : "male");
        } else {
            int otyp = glyph_to_obj(glyph);

            if (glyph_is_generic_object(glyph)) {
                field_str("kind", "object class");
                /* the generic object [n] stands for class n */
                field_str("objectClass", table_entry(LSK_OBJCLASS, LSK_OBJCLASS_N, otyp));
            } else if (!OBJ_NAME(objects[otyp])) {
                field_str("kind", "appearance");
                field_str("appearance", object_key(otyp));
            } else {
                field_str("kind", "object");
                field_str("object", object_key(otyp));
            }
        }
        end_map();
    } else {
        field_str("kind", "unexplored");
    }
    end_map();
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
        emit(",");
    emit(s);
    need_comma[jdepth] = 1;
}

/* a reference to an entity owned by `part` */
static void
value_ref_in(const char *part, const char *kind, const char *prefix, long n)
{
    char b[128];

    if (!strcmp(part, cur_part))
        Sprintf(b, "#/entities/%s/%s:%ld", kind, prefix, n);
    else
        Sprintf(b, "%s#/entities/%s/%s:%ld", part, kind, prefix, n);
    begin_map();
    key("$ref");
    value_str(b);
    end_map();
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
value_object_ref(struct obj *o)
{
    if (!o)
        value_null();
    else
        value_ref_in(object_part(o), "objects", "object", o->o_id);
}

static void
value_monster_ref(struct monst *m)
{
    if (!m)
        value_null();
    else
        value_ref_in(monster_part(m), "monsters", "monster", m->m_id);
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
    begin_map();
    key("levelId"), value_level(lev);
    field_str("dungeon", dungeon_name(lev->dnum));
    field_int("depth", depth(lev));
    field_int("ledger", ledger_no(lev));
    end_map();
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
    begin_map();
    switch (o->where) {
    case OBJ_FLOOR:
        field_str("kind", "floor");
        field_str("level", level_part);
        break;
    case OBJ_BURIED:
        field_str("kind", "buried");
        field_str("level", level_part);
        break;
    case OBJ_CONTAINED:
        field_str("kind", "contained");
        key("container"), value_object_ref(o->ocontainer);
        break;
    case OBJ_INVENT:
        field_str("kind", "hero-inventory");
        break;
    case OBJ_MINVENT:
        field_str("kind", "monster-inventory");
        key("monster"), value_monster_ref(o->ocarry);
        break;
    case OBJ_ONBILL:
        field_str("kind", "shop-bill");
        key("shopkeeper"), value_monster_ref(billing_shopkeeper(o));
        break;
    case OBJ_MIGRATING: {
        d_level to, from;
        long mask = o->owornmask;
        static const long traits[] = { M2_UNDEAD, M2_WERE, M2_HUMAN, M2_ELF,
                                       M2_DWARF, M2_GNOME, M2_ORC, M2_DEMON,
                                       M2_GIANT };
        int i;

        field_str("kind", "migrating");
        to.dnum = o->ox, to.dlevel = o->oy;
        from.dnum = o->omigr_from_dnum, from.dlevel = o->omigr_from_dlevel;
        key("destination");
        if (to.dlevel > 0)
            put_level_address(&to);
        else
            value_null();
        key("migrationOrigin"), put_level_address(&from);
        field_str("arrival", table_entry(LSK_MIGR_ARRIVAL, LSK_MIGR_ARRIVAL_N,
                          (int) (mask & 0xff)));
        field_bool("doNotBreak", mask & MIGR_NOBREAK);
        field_bool("doNotScatter", mask & MIGR_NOSCATTER);
        field_bool("toSpecies", mask & MIGR_TO_SPECIES);
        field_bool("leftovers", mask & MIGR_LEFTOVERS);
        key("migrationTraits");
        begin_list();
        if (mask & MIGR_TO_SPECIES)
            for (i = 0; i < SIZE(traits); i++)
                if (o->corpsenm & traits[i])
                    value_str(valkey(LSK_MIGR_TRAIT, traits[i]));
        end_list();
        break;
    }
    case OBJ_DELETED:
        field_str("kind", "deleted");
        break;
    default:
        field_str("kind", "free");
    }
    end_map();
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
        field_int("enchantment", spe);
        break;
    case LSK_SK_CHARGES:
        field_int("charges", spe);
        break;
    case LSK_SK_CORPSE:
    case LSK_SK_FIGURINE:
    case LSK_SK_STATUE: {
        int g = spe & (CORPSTAT_GENDER);

        field_str("species", monster_key(o->corpsenm));
        field_str("gender", g == CORPSTAT_MALE ? "male" : g == CORPSTAT_FEMALE
                     ? "female" : g == CORPSTAT_NEUTER ? "neuter"
                     : "unspecified");
        if (kind == LSK_SK_STATUE)
            field_bool("historic", spe & CORPSTAT_HISTORIC);
        break;
    }
    case LSK_SK_EGG:
        key("species");
        if (o->corpsenm == NON_PM)
            value_null();
        else
            value_str(monster_key(o->corpsenm));
        spe = spe_within(spe, 0, 2, unmodeled_spe);
        field_bool("laidByHero", spe == 1);
        field_bool("royalJellyUpgraded", spe == 2);
        break;
    case LSK_SK_TIN:
        if (spe == 1) {
            field_str("tinContents", "spinach");
        } else if (o->corpsenm == NON_PM) {
            field_str("tinContents", "empty");
            if (spe)
                *unmodeled_spe = spe;
        } else {
            field_str("tinContents", "monster");
            if (spe < 0 && -spe - 1 < LSK_TIN_PREP_N)
                field_str("preparation", LSK_TIN_PREP[-spe - 1]);
            else if (spe != 0)
                *unmodeled_spe = spe;
        }
        key("species");
        if (o->corpsenm == NON_PM)
            value_null();
        else
            value_str(monster_key(o->corpsenm));
        break;
    case LSK_SK_FRUIT:
        key("fruit"), value_id("fruit", spe);
        break;
    case LSK_SK_CANDY_WRAPPER:
        field_str("wrapper", LSK_CANDY[spe_within(spe, 1, LSK_CANDY_N - 1,
                                           unmodeled_spe)]);
        break;
    case LSK_SK_TOWEL:
        field_int("wetness", spe_within(spe, 0, 7, unmodeled_spe));
        break;
    case LSK_SK_CANDELABRUM:
        field_int("attachedCandles", spe_within(spe, 0, 7, unmodeled_spe));
        break;
    case LSK_SK_MAGIC_LAMP:
        field_bool("djinniPresent", spe_within(spe, 0, 1, unmodeled_spe));
        break;
    case LSK_SK_SPECIAL_CONTAINER:
        spe = spe_within(spe, 0, 2, unmodeled_spe);
        field_str("specialContents", spe == 1 ? "Schrodinger's cat"
                              : spe == 2 ? "royal coffers" : "ordinary");
        break;
    case LSK_SK_LEASH:
        key("leashedMonster");
        if (o->leashmon)
            value_ref_in(level_part, "monsters", "monster", o->leashmon);
        else
            value_null();
        break;
    case LSK_SK_POTION_ORIGIN:
        field_bool("fromSink", o->corpsenm == 1);
        break;
    case LSK_SK_SPELLBOOK_STUDY:
    case LSK_SK_NOVEL:
        if (kind == LSK_SK_NOVEL)
            field_int("novelIndex", o->novelidx);
        if (o->spestudied) /* default 0, left out as the reference does */
            field_int("studyCount", o->spestudied);
        if (spe)
            *unmodeled_spe = spe;
        break;
    case LSK_SK_SCARE_MONSTER_SCROLL:
        spe = spe_within(spe, 0, 1, unmodeled_spe);
        field_str("pickupState", spe ? "picked up" : "untouched");
        break;
    case LSK_SK_MAIL_SCROLL:
        spe = spe_within(spe, 0, 2, unmodeled_spe);
        field_str("provenance", spe == 1 ? "bones or wish" : spe == 2 ? "written"
                         : "normal");
        break;
    case LSK_SK_VENOM:
        field_bool("createdByHero", spe_within(spe, 0, 1, unmodeled_spe));
        break;
    case LSK_SK_LIGHT_ORIGIN:
        field_bool("transformedFromSpecialLight",
           spe_within(spe, 0, 1, unmodeled_spe) == 0);
        break;
    case LSK_SK_STACK_VARIANT:
        field_int("stackVariant", spe_within(spe, 0, 7, unmodeled_spe));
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
    begin_map();
    key("id"), value_id("object", o->o_id);
    field_str("type", object_key(o->otyp));
    put_object_placement(o);
    if (o->where == OBJ_FLOOR || o->where == OBJ_BURIED)
        field_coord("position", o->ox, o->oy);
    else
        field_null("position");
    field_int64("quantity", o->quan);
    field_int("weight", o->owt);
    letter[0] = o->invlet, letter[1] = 0;
    field_str("inventoryLetter", letter);
    key("artifact");
    if (o->oartifact)
        value_str(ls_artifact_key(o->oartifact));
    else
        value_null();
    field_int64("age", o->age);
    field_int64("wornMask", o->where == OBJ_MIGRATING ? 0 : o->owornmask);
    field_int64("propertiesMask", 0);
    field_int("nutritionRemaining", o->oeaten);
    field_int("timersAttached", o->timed);
    key("condition");
    begin_map();
    field_int("primaryDamage", o->oeroded);
    field_int("secondaryDamage", o->oeroded2);
    field_bool("damageProof", o->oerodeproof);
    field_int("rechargeCount", o->recharged);
    field_bool("onIce", o->otyp == CORPSE && o->recharged);
    field_bool("locked", c.broken == 1 && o->olocked);
    field_bool("broken", c.broken && o->obroken);
    field_bool("hazardActive", c.hazard && o->otrapped);
    end_map();
    field_bool("blessed", o->blessed);
    field_bool("cursed", o->cursed);
    field_bool("knownExact", o->known);
    field_bool("knownDescription", o->dknown);
    field_bool("knownBuc", o->bknown);
    field_bool("knownErosionProof", o->rknown);
    field_bool("knownContents", o->cknown);
    field_bool("knownLock", o->lknown);
    field_bool("knownTrap", o->tknown);
    field_bool("unpaid", o->unpaid);
    field_bool("noCharge", o->no_charge);
    field_bool("lit", o->lamplit);
    field_bool("greased", o->greased);
    field_bool("globby", o->globby);
    field_bool("pickedUpPreviously", o->pickup_prev);
    field_bool("ghostly", o->ghostly);
    field_str("lossReason", losses[o->how_lost <= 4 ? o->how_lost : 0]);
    field_str("nameSource", !has_oname(o) ? "none" : o->oartifact ? "artifact"
                     : o->ghostly ? "bones" : "player");
    key("contents");
    begin_list();
    for (in = o->cobj; in; in = in->nobj)
        value_id("object", in->o_id);
    end_list();
    put_object_state(o, &unmodeled_spe);
    key("extra");
    begin_map();
    field_str("givenName", has_oname(o) ? ONAME(o) : (char *) 0);
    key("attachedMonster");
    if (has_omonst(o))
        put_monster_record(OMONST(o), TRUE);
    else
        value_null();
    key("associatedIdentity");
    if (has_omid(o) && OMID(o) && !o->globby)
        value_id("monster", OMID(o));
    else
        value_null();
    key("billingWeight");
    if (has_omid(o) && OMID(o) && o->globby)
        value_int(OMID(o));
    else
        value_null();
    end_map();
    key("unmodeledState");
    begin_map();
    if (unmodeled_spe != NO_SPE)
        field_int("spe", unmodeled_spe);
    if (LSK_OBJDEF[like].state == LSK_SK_POTION_ORIGIN
        && o->fromsink != 0 && o->fromsink != 1)
        field_int("corpsenm", o->corpsenm);
    if (o->otrapped && !c.hazard)
        field_int("otrapped", 1);
    if (o->obroken && !c.broken)
        field_int("obroken", 1);
    if (o->olocked && c.broken != 1)
        field_int("olocked", 1);
    if (o->bypass)
        field_int("bypass", 1);
    if (o->usecount && objects[like].oc_class != SPBOOK_CLASS)
        field_int("usecount", o->usecount);
    end_map();
    key("extensions");
    begin_map();
    if (o->otyp == SADDLE && o->where != OBJ_MIGRATING
        && o->corpsenm != NON_PM) {
        /* corpsenm overloaded: the m_id of the steed that wore it */
        key("org.nethack.saddle-carrier-history");
        begin_map();
        key("formerCarrier"), value_id("monster", o->corpsenm);
        end_map();
    }
    end_map();
    end_map();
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
    begin_map();
    switch (ap_type) {
    case M_AP_FURNITURE:
        field_str("kind", "map feature");
        field_str("value", table_entry(LSK_MAPSYM, LSK_MAPSYM_N, (int) appearance));
        if (appearance == S_altar)
            field_str("altarAlignment", alignment_key(Amask2align(corpsenm)));
        break;
    case M_AP_OBJECT:
        field_str("kind", "object");
        field_str("value", object_key((int) appearance));
        if (appearance == CORPSE || appearance == STATUE
            || appearance == FIGURINE || appearance == EGG
            || appearance == TIN) {
            key("objectSpecies");
            if (corpsenm != NON_PM)
                value_str(monster_key(corpsenm));
            else
                value_null();
        } else if (appearance == SLIME_MOLD) {
            key("fruit"), value_id("fruit", corpsenm);
        }
        break;
    case M_AP_MONSTER:
        field_str("kind", "monster");
        field_str("value", monster_key((int) appearance));
        break;
    default:
        field_str("kind", "self");
        field_null("value");
    }
    field_bool("descriptionKnown", dknown);
    end_map();
}

static void
put_monster_extra(struct monst *m)
{
    char parent[32];

    Sprintf(parent, "monster:%u", m->m_id);
    key("extra");
    begin_map();
    field_str("givenName", has_mgivenname(m) ? MGIVENNAME(m) : (char *) 0);
    key("pet");
    if (has_edog(m)) {
        struct edog *e = EDOG(m);

        begin_map();
        field_str("parentMonster", parent);
        field_int64("lastDropMove", e->droptime);
        field_int("lastDropDistance", e->dropdist);
        field_int("apport", e->apport);
        field_int64("lastWhistleMove", e->whistletime);
        field_int64("hungryAtMove", e->hungrytime);
        field_coord("previousGoal", e->ogoal.x, e->ogoal.y);
        field_int("abuse", e->abuse);
        field_int("revivals", e->revivals);
        field_int("maximumHpPenalty", e->mhpmax_penalty);
        field_bool("heroTriedToKill", e->killed_by_u);
        end_map();
    } else {
        value_null();
    }
    key("minion");
    if (has_emin(m)) {
        begin_map();
        field_str("parentMonster", parent);
        field_str("alignment", alignment_key(EMIN(m)->min_align));
        field_bool("renegade", EMIN(m)->renegade);
        end_map();
    } else {
        value_null();
    }
    key("priest");
    if (has_epri(m)) {
        struct epri *e = EPRI(m);

        begin_map();
        field_str("parentMonster", parent);
        field_str("shrineAlignment", alignment_key(e->shralign));
        key("shrineRoom"), value_id("room", e->shroom - ROOMOFFSET);
        field_coord("shrinePosition", e->shrpos.x, e->shrpos.y);
        key("shrineLevel"), value_level(&e->shrlevel);
        field_int("cheapskateCount", e->cheapskate_count);
        field_int64("lastIntoneMove", e->intone_time);
        field_int64("lastEnterMove", e->enter_time);
        field_int64("lastHostileMove", e->hostile_time);
        field_int64("lastPeacefulMove", e->peaceful_time);
        end_map();
    } else {
        value_null();
    }
    key("shopkeeper");
    if (has_eshk(m)) {
        struct eshk *e = ESHK(m);
        int i;

        begin_map();
        field_str("parentMonster", parent);
        field_int64("robbed", e->robbed);
        field_int64("credit", e->credit);
        field_int64("debit", e->debit);
        field_int64("loan", e->loan);
        field_str("shopType", table_entry(LSK_ROOMTYPE, LSK_ROOMTYPE_N, e->shoptype));
        key("shopRoom"), value_id("room", e->shoproom - ROOMOFFSET);
        field_bool("following", e->following);
        field_bool("surcharge", e->surcharge);
        field_bool("dismissKops", e->dismiss_kops);
        field_coord("homePosition", e->shk.x, e->shk.y);
        field_coord("doorPosition", e->shd.x, e->shd.y);
        key("shopLevel"), value_level(&e->shoplevel);
        key("bill");
        begin_list();
        for (i = 0; i < e->billct; i++) {
            begin_map();
            key("objectId"), value_id("object", e->bill[i].bo_id);
            field_bool("usedUp", e->bill[i].useup);
            field_int64("unitPrice", e->bill[i].price);
            field_int64("usedQuantity", e->bill[i].bquan);
            end_map();
        }
        end_list();
        field_bool("occupancyRecheckPending", e->bill_p == (struct bill_x *) -1000);
        field_int("breakSequence", e->break_seq);
        field_bool("sequenceWasPeaceful", e->seq_peaceful);
        field_int("visitCount", e->visitct);
        field_str("customerName", e->customer);
        field_str("shopkeeperName", e->shknam);
        end_map();
    } else {
        value_null();
    }
    key("vaultGuard");
    if (has_egd(m)) {
        struct egd *e = EGD(m);
        int i;

        begin_map();
        field_str("parentMonster", parent);
        field_int("restoreCursor", e->fcbeg);
        field_int("constructedLength", e->fcend);
        key("vaultRoom"), value_id("room", e->vroom);
        field_coord("goal", e->gdx, e->gdy);
        field_coord("previousPosition", e->ogx, e->ogy);
        key("homeLevel"), value_level(&e->gdlevel);
        field_int("warningCount", e->warncnt);
        field_int("dropGoldDemandCount", e->dropgoldcnt);
        field_bool("released", e->gddone);
        field_int64("witnessFlags", e->witness);
        key("fakeCorridor");
        begin_list();
        for (i = 0; i < e->fcend; i++) {
            begin_map();
            field_coord("position", e->fakecorr[i].fx, e->fakecorr[i].fy);
            key("state");
            put_terrain_flag_state(e->fakecorr[i].ftyp, e->fakecorr[i].flags);
            end_map();
        }
        end_list();
        end_map();
    } else {
        value_null();
    }
    key("bones");
    if (has_ebones(m)) {
        struct ebones *e = EBONES(m);

        begin_map();
        field_str("parentMonster", parent);
        field_str("role", table_entry(LSK_ROLE, LSK_ROLE_N, e->role));
        field_str("race", table_entry(LSK_RACE, LSK_RACE_N, e->race));
        key("oldAlignment");
        begin_map();
        field_str("type", alignment_key(e->oldalign.type));
        field_int("record", e->oldalign.record);
        field_int("abuse", e->oldalign.abuse);
        end_map();
        field_int("experienceLevelAtDeath", e->deathlevel);
        field_int("luck", e->luck);
        field_str("species", monster_key(e->mnum));
        field_bool("female", e->female);
        field_bool("demigod", e->demigod);
        field_bool("crowned", e->crowned);
        end_map();
    } else {
        value_null();
    }
    end_map();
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

    begin_map();
    key("id"), value_id("monster", m->m_id);
    field_str("species", monster_key(m->data ? monsndx(m->data) : m->mnum));
    key("originalShapechangerSpecies");
    if (m->cham >= LOW_PM)
        value_str(monster_key(m->cham));
    else
        value_null();
    field_str("placement", placement);
    if (m->mx || m->my)
        field_coord("position", m->mx, m->my);
    else
        field_null("position");
    if (migr)
        field_coord("believedHeroPosition", 0, 0);
    else
        field_coord("believedHeroPosition", m->mux, m->muy);
    key("track");
    begin_list();
    if (!migr)
        for (i = 0; i < MTSZ; i++)
            value_coord(m->mtrack[i].x, m->mtrack[i].y);
    end_list();
    field_coord("goal", m->mgoal.x, m->mgoal.y);
    field_int("hitPoints", m->mhp);
    field_int("maximumHitPoints", m->mhpmax);
    field_int("level", m->m_lev);
    field_int("alignmentValue", m->malign);
    field_int("movement", m->movement);
    field_str("speed", speed_key(m->mspeed));
    field_str("intrinsicSpeed", speed_key(m->permspeed));
    field_int64("lastMove", m->mlstmv);
    field_int("specialCooldown", m->mspec_used);
    field_int("eatingTurns", m->meating);
    field_int("tameness", m->mtame);
    field_int("fleeTurns", m->mfleetim);
    field_int("blindTurns", m->mblinded);
    field_int("frozenTurns", m->mfrozen);
    field_int64("strategy", (unsigned long) m->mstrategy);
    field_int64("trapKnowledge", m->mtrapseen);
    key("transitState");
    begin_map();
    field_bool("bubbleMoving", st & MON_BUBBLEMOVE);
    field_bool("endgameFree", st & MON_ENDGAME_FREE);
    field_bool("endgameMigrating", st & MON_ENDGAME_MIGR);
    field_bool("obliterate", st & MON_OBLITERATE);
    field_bool("stillArriving", st & MON_STILL_ARRIVING);
    end_map();
    if (migr) {
        d_level to, from;

        to.dnum = m->mux, to.dlevel = m->muy;
        from.dnum = m->mtrack[2].x, from.dlevel = m->mtrack[2].y;
        key("destinationLevel"), value_level(&to);
        field_str("arrivalMode", table_entry(LSK_MIGR_ARRIVAL, LSK_MIGR_ARRIVAL_N,
                              m->mtrack[0].x));
        field_coord("preferredPosition", m->mtrack[1].x, m->mtrack[1].y);
        key("originLevel"), put_level_address(&from);
        field_bool("arrivingFromDeeperLevel", m->mtrack[0].y & 1);
        field_bool("originWasWizardTower", m->mtrack[0].y & 2);
    }
    field_bool("speciesLeftovers", m->migflags & MIGR_LEFTOVERS);
    field_int64("intrinsicResistances", m->mintrinsics);
    field_int64("extrinsicResistances", m->mextrinsics);
    field_int64("observedHeroResistances", m->seen_resistance);
    key("statuses");
    begin_map();
    field_bool("female", m->female);
    field_bool("invisible", m->minvis);
    field_bool("invisibilityBlocked", m->invis_blkd);
    field_bool("intrinsicallyInvisible", m->perminvis);
    field_bool("cancelled", m->mcan);
    field_bool("buried", m->mburied);
    field_bool("undetected", m->mundetected);
    field_bool("canSee", m->mcansee);
    field_bool("revived", m->mrevived);
    field_bool("cloned", m->mcloned);
    field_bool("vengeful", m->mavenge);
    field_bool("fleeing", m->mflee);
    field_bool("sleeping", m->msleeping);
    field_bool("stunned", m->mstun);
    field_bool("canMove", m->mcanmove);
    field_bool("confused", m->mconf);
    field_bool("peaceful", m->mpeaceful);
    field_bool("trapped", m->mtrapped);
    field_bool("leashed", m->mleashed);
    field_bool("shopkeeper", m->isshk);
    field_bool("minion", m->isminion);
    field_bool("vaultGuard", m->isgd);
    field_bool("priest", m->ispriest);
    field_bool("wizard", m->iswiz);
    field_bool("temporarilyLit", m->mtemplit);
    field_bool("everSeen", m->meverseen);
    field_bool("currentlySpotted", m->mspotted);
    field_bool("wandExperienced", m->mwandexp);
    field_bool("generatedWithLevel", m->mgenmklev);
    end_map();
    key("appearance");
    put_appearance(M_AP_TYPE(m), m->mappearance,
                   has_mcorpsenm(m) ? MCORPSENM(m) : NON_PM,
                   (m->m_ap_type & M_AP_F_DKNOWN) != 0);
    key("inventory");
    begin_list();
    for (o = m->minvent; o; o = o->nobj)
        value_id("object", o->o_id);
    end_list();
    key("wielded"), value_object_ref(m->mw);
    field_int64("wornMask", m->misc_worn_check & ~I_SPECIAL);
    field_bool("gearRecheckPending", m->misc_worn_check & I_SPECIAL);
    field_str("weaponPreference", table_entry(LSK_WEAPONCHECK, LSK_WEAPONCHECK_N,
                               m->weapon_check));
    key("wormState");
    begin_map();
    if (!m->wormno) {
        field_str("kind", "none");
    } else if (migr || !strcmp(placement, "detached")) {
        field_str("kind", "detached segments");
        field_int("segmentCount", m->wormno);
    } else {
        field_str("kind", "level worm");
        key("wormId"), value_id("worm", m->wormno);
    }
    end_map();
    put_monster_extra(m);
    key("extensions"), begin_map(), end_map();
    key("unmodeledState");
    begin_map();
    if (st & ~(MON_DETACH | MON_MIGRATING | MON_LIMBO
               | MON_ENDGAME_FREE | MON_ENDGAME_MIGR | MON_OBLITERATE
               | MON_BUBBLEMOVE | MON_STILL_ARRIVING))
        field_int("mstate", st);
    end_map();
    end_map();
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
    begin_map();
    for (i = 0; i < A_MAX; i++)
        field_int(attr_names[i], a->a[i]);
    end_map();
}

static void
room_list(const char *k, const char *rooms)
{
    key(k);
    begin_list();
    for (; *rooms; rooms++)
        value_id("room", *rooms - ROOMOFFSET);
    end_list();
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

    begin_map();
    field_coord("position", u.ux, u.uy);
    field_coord("previousPosition", u.ux0, u.uy0);
    key("direction");
    begin_map();
    field_int("dx", u.dx), field_int("dy", u.dy), field_int("dz", u.dz);
    end_map();
    if (svc.context.travel)
        field_coord("travelTarget", u.tx, u.ty);
    else
        field_null("travelTarget");
    key("level"), value_level(&u.uz);
    key("previousLevel"), value_level(&u.uz0);
    key("destinationLevel");
    if (u.utotype)
        value_level(&u.utolev);
    else
        value_null();
    key("destinationType");
    begin_map();
    field_str("mechanism", (u.utotype & UTOTYPE_PORTAL) ? "portal"
                    : (u.utotype & UTOTYPE_FALLING) ? "falling"
                    : (u.utotype & UTOTYPE_ATSTAIRS) ? "stairs" : "ordinary");
    field_bool("removePortal", u.utotype & UTOTYPE_RMPORTAL);
    field_bool("deferred", u.utotype & UTOTYPE_DEFERRED);
    end_map();
    key("cameFromLevel"), value_level(&u.ucamefrom);
    field_bool("moved", u.umoved);
    field_int("corridorTurnBias", u.last_str_turn);
    field_int("movementPoints", u.umovement);
    key("experience");
    begin_map();
    field_int("currentLevel", u.ulevel);
    field_int("highestRecoverableLevel", u.ulevelmax);
    field_int("highestLevelEver", u.ulevelpeak);
    field_int64("experiencePoints", u.uexp);
    field_int64("scoreExperience", u.urexp);
    key("levelHpGains");
    begin_list();
    for (i = 0; i < MAXULEV; i++)
        value_int(u.uhpinc[i]);
    end_list();
    key("levelEnergyGains");
    begin_list();
    for (i = 0; i < MAXULEV; i++)
        value_int(u.ueninc[i]);
    end_list();
    end_map();
    key("health");
    begin_map();
    field_int("current", u.uhp), field_int("maximum", u.uhpmax), field_int("peakMaximum", u.uhppeak);
    end_map();
    key("energy");
    begin_map();
    field_int("current", u.uen), field_int("maximum", u.uenmax), field_int("peakMaximum", u.uenpeak);
    end_map();
    key("polymorph");
    begin_map();
    field_str("baseSpecies", monster_key(u.umonster));
    field_str("currentSpecies", monster_key(u.umonnum));
    key("chameleonBaseSpecies");
    if (u.mcham >= LOW_PM)
        value_str(monster_key(u.mcham));
    else
        value_null();
    field_int("currentHp", u.mh);
    field_int("maximumHp", u.mhmax);
    field_int("remainingTurns", u.mtimedone);
    put_attribute_set("savedHumanCurrentAttributes", &u.macurr);
    put_attribute_set("savedHumanMaximumAttributes", &u.mamax);
    field_str("savedHumanGender", gender_key(u.mfemale));
    key("appearance");
    put_appearance(M_AP_TYPE(&gy.youmonst), gy.youmonst.mappearance,
                   NON_PM, (gy.youmonst.m_ap_type & M_AP_F_DKNOWN) != 0);
    end_map();
    key("attributes");
    begin_map();
    for (i = 0; i < A_MAX; i++) {
        key(attr_names[i]);
        begin_map();
        field_int("current", u.acurr.a[i]);
        field_int("maximum", u.amax.a[i]);
        field_int("bonus", u.abon.a[i]);
        field_int("exercise", u.aexe.a[i]);
        field_int("temporary", u.atemp.a[i]);
        field_int("temporaryTimeout", u.atime.a[i]);
        end_map();
    }
    end_map();
    key("properties");
    begin_map();
    for (i = 1; i <= LAST_PROP; i++) {
        key(table_entry(LSK_PROPERTY, LSK_PROPERTY_N, i));
        begin_map();
        field_int64("intrinsic", u.uprops[i].intrinsic);
        field_int64("extrinsic", u.uprops[i].extrinsic);
        field_int64("blocked", u.uprops[i].blocked);
        end_map();
    }
    end_map();
    key("visionRanges");
    begin_map();
    field_int("night", u.nv_range);
    field_int("xray", u.xray_range);
    field_int("unblindTelepathy", u.unblind_telepat_range);
    end_map();
    key("hunger");
    begin_map();
    field_int("nutrition", u.uhunger);
    field_str("category", hunger_key(u.uhs));
    end_map();
    key("alignment");
    begin_map();
    field_str("type", alignment_key(u.ualign.type));
    field_int("record", u.ualign.record);
    field_int("abuse", u.ualign.abuse);
    field_str("baseOriginal", alignment_key(u.ualignbase[A_ORIGINAL]));
    field_str("baseCurrent", alignment_key(u.ualignbase[A_CURRENT]));
    end_map();
    key("luck");
    begin_map();
    field_int("base", u.uluck), field_int("carriedBonus", u.moreluck);
    end_map();
    key("combatBonuses");
    begin_map();
    field_int("toHit", u.uhitinc);
    field_int("damage", u.udaminc);
    field_int("armorClass", u.uac);
    field_int("spellProtection", u.uspellprot);
    field_int("spellProtectionRemaining", u.usptime);
    field_int("spellProtectionInterval", u.uspmtime);
    end_map();
    key("prayer");
    begin_map();
    field_int("godAnger", u.ugangr);
    field_int("artifactGifts", u.ugifts);
    field_int("blessing", u.ublessed);
    field_int("blessingCooldown", u.ublesscnt);
    field_bool("invulnerable", u.uinvulnerable);
    field_int("demigodTurns", u.udg_cnt);
    end_map();
    key("rooms");
    begin_map();
    room_list("currentRooms", u.urooms);
    room_list("previousRooms", u.urooms0);
    room_list("enteredRooms", u.uentered);
    room_list("currentShops", u.ushops);
    room_list("previousShops", u.ushops0);
    room_list("enteredShops", u.ushops_entered);
    room_list("leftShops", u.ushops_left);
    end_map();
    key("trap");
    begin_map();
    field_str("kind", u.utrap && u.utraptype < SIZE(trap_kinds)
                   ? trap_kinds[u.utraptype] : "none");
    field_int("remainingTurns", u.utrap);
    end_map();
    key("swallowing");
    begin_map();
    field_bool("active", u.uswallow);
    field_int("swallowedTurns", u.uswldtim);
    key("stuckTo"), value_monster_ref(u.ustuck);
    end_map();
    key("riding");
    begin_map();
    key("steed"), value_monster_ref(u.usteed);
    field_int("gallopTurns", u.ugallop);
    field_int64("totalRidingTurns", u.urideturns);
    end_map();
    key("punishment");
    begin_map();
    key("ball"), value_object_ref(uball);
    key("chain"), value_object_ref(uchain);
    field_int("feltMask", u.bc_felt);
    key("displayOrder");
    begin_list();
    if (uball && uchain && uball->where == OBJ_FLOOR
        && uchain->where == OBJ_FLOOR && uball->ox == uchain->ox
        && uball->oy == uchain->oy) {
        struct obj *o = svl.level.objects[uball->ox][uball->oy];

        /* bottom-up, from the pile itself (u.bc_order is kept current
           only while the hero is blind) */
        while (o && o != uball && o != uchain)
            o = o->nexthere;
        if (o == uchain) /* the chain is above the ball */
            value_str("ball"), value_str("chain");
        else
            value_str("chain"), value_str("ball");
    }
    end_list();
    /* never punished, the C still has its zeroed start; the reference
       writes that as unexplored (NO_GLYPH) */
    key("ballUnderlyingGlyph"), put_remembered_glyph(u.bglyph ? u.bglyph : NO_GLYPH);
    key("chainUnderlyingGlyph"), put_remembered_glyph(u.cglyph ? u.cglyph : NO_GLYPH);
    end_map();
    key("equipment");
    begin_map();
    key("primaryWeapon"), value_object_ref(uwep);
    key("secondaryWeapon"), value_object_ref(uswapwep);
    key("quiver"), value_object_ref(uquiver);
    key("armor"), value_object_ref(uarm);
    key("cloak"), value_object_ref(uarmc);
    key("helmet"), value_object_ref(uarmh);
    key("shield"), value_object_ref(uarms);
    key("gloves"), value_object_ref(uarmg);
    key("boots"), value_object_ref(uarmf);
    key("shirt"), value_object_ref(uarmu);
    key("amulet"), value_object_ref(uamul);
    key("leftRing"), value_object_ref(uleft);
    key("rightRing"), value_object_ref(uright);
    key("facewear"), value_object_ref(ublindf);
    key("skin"), value_object_ref(uskin);   /* dragon scales grown into */
    field_bool("showBashingReminder", gu.unweapon);
    end_map();
    key("inventory");
    begin_list();
    for (o = gi.invent; o; o = o->nobj)
        value_id("object", o->o_id);
    end_list();
    key("skills");
    begin_map();
    field_int("slots", u.weapon_slots);
    field_int("advances", u.skills_advanced);
    key("advancementHistory");
    begin_list();
    for (i = 0; i < u.skills_advanced; i++)
        value_str(table_entry(LSK_SKILL, LSK_SKILL_N, u.skill_record[i]));
    end_list();
    key("skills");
    begin_map();
    for (i = 0; i < P_NUM_SKILLS; i++) {
        key(table_entry(LSK_SKILL, LSK_SKILL_N, i));
        begin_map();
        field_int("current", u.weapon_skills[i].skill);
        field_int("maximum", u.weapon_skills[i].max_skill);
        field_int("advance", u.weapon_skills[i].advance);
        end_map();
    }
    end_map();
    field_bool("twoWeaponing", u.twoweap);
    end_map();
    key("spells");
    begin_list();
    for (i = 0; i < MAXSPELL && svs.spl_book[i].sp_id != NO_SPELL; i++) {
        begin_map();
        field_str("spell", object_key(svs.spl_book[i].sp_id));
        field_int("level", svs.spl_book[i].sp_lev);
        field_int("knowledge", svs.spl_book[i].sp_know);
        end_map();
    }
    end_list();
    key("conduct");
    begin_map();
    field_int("animalFood", u.uconduct.unvegetarian);
    field_int("animalProduct", u.uconduct.unvegan);
    field_int("food", u.uconduct.food);
    field_int("gnostic", u.uconduct.gnostic);
    field_int("weaponHits", u.uconduct.weaphit);
    field_int("kills", u.uconduct.killer);
    field_int("literate", u.uconduct.literate);
    field_int("objectPolymorphs", u.uconduct.polypiles);
    field_int("selfPolymorphs", u.uconduct.polyselfs);
    field_int("wishes", u.uconduct.wishes);
    field_int("artifactWishes", u.uconduct.wisharti);
    field_int("historicElbereth", u.uconduct.hf_reserved1);
    field_int("sokobanCheats", u.uconduct.sokocheat);
    field_int("petsObtained", u.uconduct.pets);
    field_int("reserved1", u.uconduct.reserved1);
    field_int("reserved2", u.uconduct.reserved2);
    field_int("reserved3", u.uconduct.reserved3);
    field_int("reserved4", u.uconduct.reserved4);
    end_map();
    key("roleplay");
    begin_map();
    field_bool("blind", u.uroleplay.blind);
    field_bool("nudist", u.uroleplay.nudist);
    field_bool("deaf", u.uroleplay.deaf);
    field_bool("pauper", u.uroleplay.pauper);
    field_bool("rerollEnabled", u.uroleplay.reroll);
    field_int("bonesFilesLoaded", u.uroleplay.numbones);
    field_int("rerollsUsed", u.uroleplay.numrerolls);
    end_map();
    key("events");
    begin_map();
    field_bool("minorOracle", u.uevent.minor_oracle);
    field_bool("majorOracle", u.uevent.major_oracle);
    field_bool("readTribute", u.uevent.read_tribute);
    field_bool("questCalled", u.uevent.qcalled);
    field_bool("questExpelled", u.uevent.qexpelled);
    field_bool("questCompleted", u.uevent.qcompleted);
    field_int("castleTuneKnowledge", u.uevent.uheard_tune);
    field_bool("openedCastleDrawbridge", u.uevent.uopened_dbridge);
    field_bool("invoked", u.uevent.invoked);
    field_bool("enteredGehennom", u.uevent.gehennom_entered);
    field_int("handOfElbereth", u.uevent.uhand_of_elbereth);
    field_bool("demigod", u.uevent.udemigod);
    field_bool("vibratingSquare", u.uevent.uvibrated);
    field_bool("ascended", u.uevent.ascended);
    field_bool("amuletWish", u.uevent.amulet_wish);
    end_map();
    key("possessions");
    begin_map();
    field_bool("amulet", u.uhave.amulet);
    field_bool("bell", u.uhave.bell);
    field_bool("book", u.uhave.book);
    field_bool("candelabrum", u.uhave.menorah);
    field_bool("questArtifact", u.uhave.questart);
    end_map();
    key("achievements");
    begin_list();
    for (i = 0; u.uachieved[i]; i++) {
        int a = u.uachieved[i];

        begin_map();
        field_str("achievement", table_entry(LSK_ACHIEVEMENT, LSK_ACHIEVEMENT_N, abs(a)));
        key("gender");
        if (a >= ACH_RNK1 && a <= ACH_RNK8)
            value_str(gender_key(a < 0));
        else if (-a >= ACH_RNK1 && -a <= ACH_RNK8)
            value_str("female");
        else
            value_null();
        end_map();
    }
    end_list();
    field_int("mortality", u.umortality);
    key("graveAriseSpecies");
    if (u.ugrave_arise >= LOW_PM)
        value_str(monster_key(u.ugrave_arise));
    else
        value_null();
    field_int64("moneyAtStart", u.umoney0);
    field_int("vaultTurns", u.uinvault);
    field_int64("sleepStartMove", u.usleep);
    key("lycanthropeSpecies");
    if (u.ulycn >= LOW_PM)
        value_str(monster_key(u.ulycn));
    else
        value_null();
    key("sicknessKinds");
    begin_list();
    if (u.usick_type & SICK_VOMITABLE)
        value_str("food poisoning");
    if (u.usick_type & SICK_NONVOMITABLE)
        value_str("illness");
    end_list();
    field_int("confuseMonsterCharges", u.umconf);
    field_int("creamBlindnessTurns", u.ucreamed);
    field_bool("inWater", u.uinwater);
    field_bool("canSenseUnsafeFood", u.uedibility);
    field_int64("lastCleansedMove", u.ucleansed);
    field_bool("buried", u.uburied);
    field_bool("undetected", u.uundetected);
    field_str("handedness", u.uhandedness ? "left-handed" : "right-handed");
    key("extensions"), begin_map(), end_map();
    end_map();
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
    c->terrain = table_entry(LSK_TERRAIN, LSK_TERRAIN_N, typ);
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
        c->dbDir = table_entry(LSK_DB_DIR, LSK_DB_DIR_N, fl & DB_DIR);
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
        field_int("wallMode", c->wallMode);
    field_bool("wallNonDiggable", c->nonDig);
    field_bool("wallNonPassable", c->nonPass);
    field_str("doorState", c->doorState);
    field_bool("doorTrapped", c->doorTrapped);
    field_int("terrainTransitionResidue", c->residue);
    field_str("drawbridgeDirection", c->dbDir);
    field_str("drawbridgeSubstrate", c->dbSub);
    field_bool("sinkLootedPudding", c->sinkPudding);
    field_bool("sinkLootedDishwasher", c->sinkDishwasher);
    field_bool("sinkLootedRing", c->sinkRing);
    field_bool("treeLooted", c->treeLooted);
    field_bool("treeSwarmReleased", c->treeSwarm);
    field_bool("throneLooted", c->throneLooted);
    field_bool("fountainLooted", c->fountainLooted);
    field_bool("fountainWarned", c->fountainWarned);
    field_str("ladderDirection", c->ladder);
    field_str("iceOrigin", c->ice);
    field_bool("graveEmpty", c->graveEmpty);
    field_str("altarAlignment", c->altar);
    field_bool("altarShrine", c->altarShrine);
    field_bool("altarSanctum", c->altarSanctum);
}

static void
put_terrain_flag_state(int typ, int fl)
{
    struct cell c;

    project_flags(typ, fl, 0, &c);
    begin_map();
    field_str("terrain", c.terrain);
    put_flag_fields(&c);
    end_map();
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
    begin_list();
    CELLS(x, y) {
        read_cell(x, y, &c);
        switch (which) {
        case 0: value_str(c.terrain); break;
        case 1: value_str(c.orientation); break;
        case 2: if (c.wallMode < 0) value_null(); else value_int(c.wallMode); break;
        case 3: value_bool(c.nonDig); break;
        case 4: value_bool(c.nonPass); break;
        case 5: value_str(c.doorState); break;
        case 6: value_bool(c.doorTrapped); break;
        case 7: value_int(c.residue); break;
        case 8: value_str(c.dbDir); break;
        case 9: value_str(c.dbSub); break;
        case 10: value_bool(c.sinkPudding); break;
        case 11: value_bool(c.sinkDishwasher); break;
        case 12: value_bool(c.sinkRing); break;
        case 13: value_bool(c.treeLooted); break;
        case 14: value_bool(c.treeSwarm); break;
        case 15: value_bool(c.throneLooted); break;
        case 16: value_bool(c.fountainLooted); break;
        case 17: value_bool(c.fountainWarned); break;
        case 18: value_bool(c.fountainBlessed); break;
        case 19: value_str(c.ladder); break;
        case 20: value_str(c.ice); break;
        case 21: value_bool(c.graveEmpty); break;
        case 22: value_bool(c.graveDisturbed); break;
        case 23: value_str(c.altar); break;
        case 24: value_bool(c.altarShrine); break;
        case 25: value_bool(c.altarSanctum); break;
        case 26: value_bool(c.digDown); break;
        case 27: value_bool(c.arborealSdoor); break;
        case 28: value_bool(c.lit); break;
        case 29: value_bool(c.wasLit); break;
        case 30: value_int(c.seenv); break;
        case 31: value_str(c.roomSearch); break;
        case 32: if (c.room < 0) value_null(); else value_id("room", c.room); break;
        case 33: value_bool(c.roomEdge); break;
        }
    }
    end_list();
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
    begin_map();
    field_int("width", COLNO);
    field_int("height", ROWNO);
    field_str("cellOrder", "row-major-yx");
    key("columns");
    begin_map();
    for (i = 0; column_names[i]; i++)
        put_column(column_names[i], i);
    end_map();
    key("memory");
    begin_map();
    key("rememberedGlyph");
    begin_list();
    CELLS(x, y) put_remembered_glyph(levl[x][y].glyph);
    end_list();
    key("lastSeenTerrain");
    begin_list();
    CELLS(x, y) value_str(table_entry(LSK_TERRAIN, LSK_TERRAIN_N, svl.lastseentyp[x][y]));
    end_list();
    end_map();
    end_map();
}

/* ---- 8, 9: a level document (the current level's globals) ---------------- */

extern void livesnap_hero_track(int *count, int *next, coord **slots); /* track.c */

static void
put_rect(const char *k, int lx, int ly, int hx, int hy)
{
    key(k);
    begin_map();
    field_int("lowX", lx), field_int("highX", hx), field_int("lowY", ly), field_int("highY", hy);
    end_map();
}

static void
put_dest(const char *k, dest_area *d)
{
    key(k);
    begin_map();
    put_rect("area", d->lx, d->ly, d->hx, d->hy);
    put_rect("exclusionArea", d->nlx, d->nly, d->nhx, d->nhy);
    end_map();
}

static void
put_level_flags(void)
{
    struct levelflags *f = &svl.level.flags;

    key("flags");
    begin_map();
    field_int("fountainCount", f->nfountains);
    field_int("sinkCount", f->nsinks);
    field_bool("hasShop", f->has_shop);
    field_bool("hasVault", f->has_vault);
    field_bool("hasZoo", f->has_zoo);
    field_bool("hasCourt", f->has_court);
    field_bool("hasMorgue", f->has_morgue);
    field_bool("hasBeehive", f->has_beehive);
    field_bool("hasBarracks", f->has_barracks);
    field_bool("hasTemple", f->has_temple);
    field_bool("hasSwamp", f->has_swamp);
    field_bool("noTeleport", f->noteleport);
    field_bool("hardFloor", f->hardfloor);
    field_bool("noMagicMapping", f->nommap);
    field_bool("heroMemory", f->hero_memory);
    field_bool("shortSightedMonsters", f->shortsighted);
    field_bool("graveyard", f->graveyard);
    field_bool("sokobanRules", f->sokoban_rules);
    field_bool("maze", f->is_maze_lev);
    field_bool("cavernous", f->is_cavernous_lev);
    field_bool("arboreal", f->arboreal);
    field_bool("hasTown", f->has_town);
    field_bool("wizardBones", f->wizard_bones);
    field_bool("corridorMaze", f->corrmaze);
    field_bool("randomMonsterGeneration", f->rndmongen);
    field_bool("deathDrops", f->deathdrops);
    field_bool("noAutoSearch", f->noautosearch);
    field_bool("fumaroles", f->fumaroles);
    field_bool("stormy", f->stormy);
    field_int("temperature", f->temperature);
    field_int64("stasisUntilMove", f->stasis_until);
    end_map();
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
    begin_map();
    field_str("id", b);
    put_rect("bounds", r->lx, r->ly, r->hx, r->hy);
    field_str("type", table_entry(LSK_ROOMTYPE, LSK_ROOMTYPE_N, r->rtype));
    field_str("originalType", table_entry(LSK_ROOMTYPE, LSK_ROOMTYPE_N, r->orig_rtype));
    field_bool("lit", r->rlit);
    field_bool("needsFilling", r->needfill);
    if (r->needfill == 2)
        field_str("fillingMode", "level flags only");
    field_bool("needsJoining", r->needjoining);
    field_int("firstDoorIndex", r->fdoor);
    field_int("doorCount", r->doorct);
    field_bool("irregular", r->irregular);
    field_int("roomNumberIndex", r->roomnoidx);
    key("subrooms");
    begin_list();
    for (i = 0; i < r->nsubrooms; i++)
        value_id("room", room_index(r->sbrooms[i]));
    end_list();
    key("resident"), value_monster_ref(r->resident);
    end_map();
}


/* every object owned by this level: floor, buried, and monsters' packs */
static void
put_level_objects(void)
{
    struct obj *o;
    struct monst *m;

    key("objects");
    begin_map();
    for (o = fobj; o; o = o->nobj)
        put_object_tree(o);
    for (o = svl.level.buriedobjlist; o; o = o->nobj)
        put_object_tree(o);
    for (m = fmon; m; m = m->nmon)
        for (o = m->minvent; o; o = o->nobj)
            put_object_tree(o);
    end_map();
}

/* 9.7: the level's gas clouds, in table order */
static void
put_regions(void)
{
    NhRegion *r;
    char b[32];
    int i, k;

    key("regions");
    begin_map();
    for (i = 0; (r = livesnap_region(i)) != 0; i++) {
        Sprintf(b, "region:%d", i + 1);
        key(b);
        begin_map();
        field_str("id", b);
        field_str("kind", "gas cloud");
        key("rectangles");
        begin_list();
        for (k = 0; k < r->nrects; k++) {
            begin_map();
            field_int("lowX", r->rects[k].lx), field_int("highX", r->rects[k].hx);
            field_int("lowY", r->rects[k].ly), field_int("highY", r->rects[k].hy);
            end_map();
        }
        end_list();
        key("attachment");
        begin_map();
        if (r->attach_2_u) {
            field_str("kind", "hero");
        } else if (r->attach_2_m) {
            field_str("kind", "monster");
            key("monster"), value_ref_in(level_part, "monsters", "monster",
                                     r->attach_2_m);
        } else {
            field_str("kind", "none");
        }
        end_map();
        field_str("enterMessage", r->enter_msg);
        field_str("leaveMessage", r->leave_msg);
        key("expirationMove");
        if (r->ttl == -1L)
            value_null();
        else
            value_int64((long long) svm.moves + r->ttl);
        field_bool("heroInside", hero_inside(r));
        field_bool("blamedOnHero", heros_fault(r));
        key("monstersInside");
        begin_list();
        for (k = 0; k < r->n_monst; k++)
            value_id("monster", r->monsters[k]);
        end_list();
        field_int("monsterRosterCapacity", leaving ? r->n_monst : r->max_monst);
        field_bool("visible", r->visible);
        field_str("displaySymbol", r->arg.a_int ? "poison cloud" : "cloud");
        field_int("damage", r->arg.a_int);
        key("extensions"), begin_map(), end_map();
        end_map();
    }
    end_map();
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
    begin_map();
    for (i = 1; i < MAX_NUM_WORMS; i++) {
        if ((n = livesnap_worm_segments(i, segs, SIZE(segs), &grow)) < 0)
            continue;
        for (m = fmon; m && m->wormno != i; m = m->nmon)
            continue;
        Sprintf(b, "worm:%d", i);
        key(b);
        begin_map();
        field_str("id", b);
        key("monster"), value_monster_ref(m);
        key("segments");
        begin_list();
        for (k = 0; k < n; k++)
            value_coord(segs[k].x, segs[k].y);
        end_list();
        field_int64("nextGrowthMove", grow);
        end_map();
    }
    end_map();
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

    begin_map();
    field_str("format", "nethack-livesnap-level-1");
    field_int("schemaVersion", 1);
    key("ruleset");
    begin_map();
    field_str("name", "NetHack"), field_str("version", "5.0.0"), field_str("variant", "upstream");
    end_map();
    field_str("partId", level_part);
    field_str("levelId", level_part);
    key("identity"), put_level_address(&u.uz);
    field_int64("lastActiveMove", leaving ? level_moves : svm.moves);
    /* a level in its file has as many region slots as regions */
    field_int("regionAllocationCapacity", leaving ? svn.n_regions : gm.max_regions);
    put_level_flags();
    key("arrival");
    begin_map();
    put_dest("upDestination", &svu.updest);
    put_dest("downDestination", &svd.dndest);
    end_map();
    put_map();
    /* a level in its file has the doors getlev counts from its rooms (a
       door added after the last room, such as a vault niche's, drops out) */
    ndoors = !leaving ? gd.doorindex
             : svn.nroom ? svr.rooms[svn.nroom - 1].fdoor
                               + svr.rooms[svn.nroom - 1].doorct
             : 0;
    key("doors");
    begin_list();
    for (i = 0; i < ndoors; i++)
        value_coord(svd.doors[i].x, svd.doors[i].y);
    end_list();
    key("rooms");
    begin_map();
    for (i = 0; i < svn.nroom; i++)
        put_room(&svr.rooms[i]);
    for (i = 0; i < gn.nsubroom; i++)
        put_room(&gs.subrooms[i]);
    end_map();
    key("roomOrder");
    begin_list();
    for (i = 0; i < svn.nroom; i++)
        value_id("room", room_index(&svr.rooms[i]));
    for (i = 0; i < gn.nsubroom; i++)
        value_id("room", room_index(&gs.subrooms[i]));
    end_list();

    key("entities");
    begin_map();
    key("monsters");
    begin_map();
    for (m = fmon; m; m = m->nmon)
        put_monster_entry(m);
    end_map();
    put_level_objects();
    key("traps");
    begin_map();
    for (t = gf.ftrap; t; t = t->ntrap) {
        Sprintf(b, "trap:%d:%d", t->tx, t->ty);
        key(b);
        begin_map();
        field_str("id", b);
        field_coord("position", t->tx, t->ty);
        field_str("type", table_entry(LSK_TRAP, LSK_TRAP_N, t->ttyp));
        key("destinationLevel");
        if (t->ttyp == LEVEL_TELEP || t->ttyp == MAGIC_PORTAL
            || t->ttyp == TRAPDOOR || t->ttyp == HOLE)
            value_level(&t->dst);
        else
            value_null();
        field_bool("seen", t->tseen);
        field_bool("triggeredOnce", t->once);
        field_bool("madeByHero", t->madeby_u);
        if (t->ttyp == TELEP_TRAP && t->teledest.x > 0)
            field_coord("destinationPosition", t->teledest.x, t->teledest.y);
        if (t->ttyp == ROLLING_BOULDER_TRAP) {
            field_coord("launchPosition", t->launch.x, t->launch.y);
            field_coord("secondaryLaunchPosition", t->launch2.x, t->launch2.y);
        }
        if (t->ttyp == PIT || t->ttyp == SPIKED_PIT)
            field_int("adjacentPitMask", t->conjoined);
        if (t->ttyp == SQKY_BOARD)
            field_int("noteIndex", t->tnote);
        key("extensions"), begin_map(), end_map();
        end_map();
    }
    end_map();
    key("engravings");
    begin_map();
    for (e = head_engr; e; e = e->nxt_engr) {
        Sprintf(b, "engraving:%d:%d", e->engr_x, e->engr_y);
        key(b);
        begin_map();
        field_str("id", b);
        field_coord("position", e->engr_x, e->engr_y);
        field_str("type", engraving_types[e->engr_type <= 6 ? e->engr_type : 0]);
        field_int64("completionMove", e->engr_time);
        field_str("actualText", e->engr_txt[actual_text]);
        field_str("rememberedText", e->engr_txt[remembered_text]);
        field_str("pristineText", e->engr_txt[pristine_text]);
        /* wiping can leave leading erased characters behind the visible
           text (wipe_engr_at), which a level save writes back */
        if (e->engr_txt[actual_text] != engr_text_space(e))
            field_str("recoverableText", engr_text_space(e));
        if (e->engr_txt[remembered_text] != engr_text_space(e) + e->engr_szeach)
            field_str("recoverableRememberedText", engr_text_space(e) + e->engr_szeach);
        field_bool("guardsObjects", e->guardobjects);
        field_bool("wipeproof", e->nowipeout);
        field_bool("read", e->eread);
        field_bool("revealed", e->erevealed);
        key("extensions"), begin_map(), end_map();
        end_map();
    }
    end_map();
    key("stairs");
    begin_map();
    for (st = gs.stairs; st; st = st->next) {
        Sprintf(b, "stair:%d:%d", st->sx, st->sy);
        key(b);
        begin_map();
        field_str("id", b);
        field_coord("position", st->sx, st->sy);
        field_bool("up", st->up);
        field_bool("ladder", st->isladder);
        key("destinationLevel"), value_level(&st->tolev);
        field_bool("traversedByHero", st->u_traversed);
        key("extensions"), begin_map(), end_map();
        end_map();
    }
    end_map();
    put_regions();
    key("lightSources");
    begin_map();
    for (ls = gl.light_base; ls; ls = ls->next)
        if (!strcmp(light_part(ls), level_part))
            put_light_source(ls, FALSE);
    end_map();
    put_worms();
    key("cemetery");
    begin_list();
    for (cem = svl.level.bonesinfo; cem; cem = cem->next) {
        begin_map();
        field_str("who", cem->who);
        field_str("deathReason", cem->how);
        field_str("deathDatetime", cem->when);
        field_coord("position", cem->frpx, cem->frpy);
        field_bool("known", cem->bonesknown);
        end_map();
    }
    end_list();
    key("shopDamage");
    begin_list();
    for (dmg = svl.level.damagelist; dmg; dmg = dmg->next) {
        begin_map();
        field_int64("createdMove", dmg->when);
        field_int64("repairCost", dmg->cost);
        field_coord("position", dmg->place.x, dmg->place.y);
        key("originalTerrain"), put_terrain_flag_state(dmg->typ, dmg->flags);
        end_map();
    }
    end_list();
    end_map();

    key("ordering");
    begin_map();
    key("monsters");
    begin_list();
    for (m = fmon; m; m = m->nmon)
        value_id("monster", m->m_id);
    end_list();
    key("floorObjects");
    begin_list();
    for (o = fobj; o; o = o->nobj)
        value_id("object", o->o_id);
    end_list();
    key("buriedObjects");
    begin_list();
    for (o = svl.level.buriedobjlist; o; o = o->nobj)
        value_id("object", o->o_id);
    end_list();
    key("piles");
    begin_list();
    for (y = 0; y < ROWNO; y++)
        for (x = 0; x < COLNO; x++)
            if (svl.level.objects[x][y]) {
                begin_map();
                field_coord("at", x, y);
                key("objects");
                begin_list();
                for (o = svl.level.objects[x][y]; o; o = o->nexthere)
                    value_id("object", o->o_id);
                end_list();
                end_map();
            }
    end_list();
    key("traps");
    begin_list();
    for (t = gf.ftrap; t; t = t->ntrap) {
        Sprintf(b, "trap:%d:%d", t->tx, t->ty);
        value_str(b);
    }
    end_list();
    key("engravings");
    begin_list();
    for (e = head_engr; e; e = e->nxt_engr) {
        Sprintf(b, "engraving:%d:%d", e->engr_x, e->engr_y);
        value_str(b);
    }
    end_list();
    key("stairs");
    begin_list();
    for (st = gs.stairs; st; st = st->next) {
        Sprintf(b, "stair:%d:%d", st->sx, st->sy);
        value_str(b);
    }
    end_list();
    key("regions");
    begin_list();
    for (i = 0; livesnap_region(i); i++)
        value_id("region", i + 1);
    end_list();
    key("lightSources");
    begin_list();
    for (ls = gl.light_base; ls; ls = ls->next)
        if (!strcmp(light_part(ls), level_part))
            put_light_id(ls);
    end_list();
    key("worms");
    begin_list();
    for (i = 1; i < MAX_NUM_WORMS; i++)
        if (livesnap_worm_segments(i, (coord *) 0, 0, &wgrow) >= 0)
            value_id("worm", i);
    end_list();
    end_map();

    key("exclusions");
    begin_list();
    for (z = sve.exclusion_zones; z; z = z->next) {
        static const char *const zones[] = {
            "down stair", "up stair", "portal", "branch", "teleport",
            "up teleport", "down teleport", "monster generation"
        };

        begin_map();
        field_str("type", (z->zonetype >= 0 && z->zonetype < SIZE(zones))
                       ? zones[z->zonetype] : "teleport");
        put_rect("rectangle", z->lx, z->ly, z->hx, z->hy);
        end_map();
    }
    end_list();
    livesnap_hero_track(&count, &next, &slots);
    key("heroTrack");
    begin_map();
    field_int("capacity", 100);
    field_int("count", count);
    field_int("nextIndex", next);
    key("slots");
    begin_list();
    for (i = 0; i < 100; i++)
        value_coord(slots[i].x, slots[i].y);
    end_list();
    end_map();
    field_null("waterLevel");
    key("specialState");
    begin_map();
    field_str("kind", "none");
    key("data"), begin_map(), end_map();
    end_map();
    key("extensions");
    begin_map();
    put_map_descriptions();
    end_map();
    end_map();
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
    value_str(b);
}

static void
put_light_source(light_source *ls, boolean global)
{
    char b[64];

    (void) global;
    light_id(ls, b);
    key(b);
    begin_map();
    field_str("id", b);
    key("target");
    if (ls->type == LS_OBJECT)
        value_object_ref(ls->id.a_obj);
    else if (ls->id.a_monst == &gy.youmonst)
        value_null();
    else
        value_monster_ref(ls->id.a_monst);
    field_int("radius", ls->range);
    field_bool("heroAttached", ls->type == LS_MONSTER && ls->id.a_monst == &gy.youmonst);
    key("extensions"), begin_map(), end_map();
    end_map();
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
    begin_map();
    if (lev->dnum >= svn.n_dgns || lev->dlevel <= 0) {
        field_str("kind", "unplaced");
    } else {
        field_str("kind", "level");
        key("level"), value_level(lev);
        field_null("position");
    }
    end_map();
}

/* The alignment order the dungeon's themed-room script shuffled when it
   loaded (nhlib.lua's `align`), or null while it is not loaded. */
static void
put_themed_order(int dnum)
{
    lua_State *L = (lua_State *) gl.luathemes[dnum];
    int i;

    if (!L) {
        value_null();
        return;
    }
    begin_list();
    lua_getglobal(L, "align");
    for (i = 1; i <= 3; i++) {
        const char *a = (lua_rawgeti(L, -1, i), lua_tostring(L, -1));

        value_str(!a ? "neutral" : !strcmp(a, "law") ? "lawful"
              : !strcmp(a, "chaos") ? "chaotic" : "neutral");
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    end_list();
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
    begin_map();
    key("dungeons");
    begin_map();
    for (i = 0; i < svn.n_dgns; i++) {
        dungeon *d = &svd.dungeons[i];
        char bone[2];

        key(LSK_DUNGEON[i]);
        begin_map();
        field_str("displayName", dungeon_name(i));
        field_str("prototype", d->proto);
        bone[0] = d->boneid, bone[1] = 0;
        field_str("bonesKey", bone);
        field_str("fillLevel", d->fill_lvl);
        field_str("themedRooms", d->themerms);
        field_int("entryLevelNumber", d->entry_lev);
        field_int("reachedLevelNumber", d->dunlev_ureached);
        field_int("levelCount", d->num_dunlevs);
        field_int("ledgerStart", d->ledger_start);
        field_int("depthStart", d->depth_start);
        field_str("alignment", amask_align(d->flags.align));
        field_bool("hellish", d->flags.hellish);
        field_bool("mazeLike", d->flags.maze_like);
        field_bool("rogueLike", d->flags.rogue_like);
        field_bool("unconnected", d->flags.unconnected);
        key("themedRoomsAlignmentOrder"), put_themed_order(i);
        end_map();
    }
    end_map();
    key("branches");
    begin_map();
    for (br = svb.branches; br; br = br->next) {
        Sprintf(b, "branch:%d", br->id);
        key(b);
        begin_map();
        field_str("id", b);
        put_branch_end("endpointA", &br->end1);
        put_branch_end("endpointB", &br->end2);
        field_str("type", br_types[br->type & 3]);
        field_str("endOrientation", br->end1_up ? "endpoint A upward"
                                         : "endpoint B upward");
        end_map();
    }
    end_map();
    key("branchOrder");
    begin_list();
    for (br = svb.branches; br; br = br->next)
        value_id("branch", br->id);
    end_list();
    key("specialLevels");
    begin_map();
    for (sl = svs.sp_levchn, k = 1; sl; sl = sl->next, k++) {
        char bone[2];

        Sprintf(b, "special:%d", k);
        key(b);
        begin_map();
        field_str("key", sl->proto);
        key("level"), value_level(&sl->dlevel);
        bone[0] = sl->boneid, bone[1] = 0;
        field_str("bonesKey", bone);
        field_int("variantCount", sl->rndlevs);
        field_str("alignment", amask_align(sl->flags.align));
        key("flags");
        begin_map();
        field_bool("town", sl->flags.town);
        field_bool("hellish", sl->flags.hellish);
        field_bool("mazeLike", sl->flags.maze_like);
        field_bool("rogueLike", sl->flags.rogue_like);
        field_bool("unconnected", sl->flags.unconnected);
        end_map();
        end_map();
    }
    end_map();
    key("specialLevelOrder");
    begin_list();
    for (sl = svs.sp_levchn, k = 1; sl; sl = sl->next, k++)
        value_id("special", k);
    end_list();
    put_generated_levels();
    field_str("mainDungeon", LSK_DUNGEON[0]);
    field_str("minesDungeon", LSK_DUNGEON[mines_dnum]);
    field_str("questDungeon", LSK_DUNGEON[quest_dnum]);
    field_str("sokobanDungeon", LSK_DUNGEON[sokoban_dnum]);
    field_str("tutorialDungeon", LSK_DUNGEON[tutorial_dnum]);
    field_str("towerDungeon", LSK_DUNGEON[tower_dnum]);
    key("levelAnchors");
    begin_map();
    key("oracle"), value_level(&oracle_level);
    key("medusa"), value_level(&medusa_level);
    key("castle"), value_level(&stronghold_level);
    key("valley"), value_level(&valley_level);
    key("sanctum"), value_level(&sanctum_level);
    key("waterPlane"), value_level(&water_level);
    key("firePlane"), value_level(&fire_level);
    key("airPlane"), value_level(&air_level);
    key("earthPlane"), value_level(&earth_level);
    key("astralPlane"), value_level(&astral_level);
    key("questHome"), value_level(&qstart_level);
    key("questLocate"), value_level(&qlocate_level);
    key("questGoal"), value_level(&nemesis_level);
    key("minesEnd"), value_level(&mineend_level);
    key("sokobanEnd"), value_level(&sokoend_level);
    key("asmodeus"), value_level(&asmodeus_level);
    key("baalzebub"), value_level(&baalzebub_level);
    key("bigRoom"), value_level(&bigroom_level);
    key("fakeWizardPortal"), value_level(&portal_level);
    key("juiblex"), value_level(&juiblex_level);
    key("knox"), value_level(&knox_level);
    key("orcus"), value_level(&orcus_level);
    key("rogueLevel"), value_level(&rogue_level);
    key("wizardTower1"), value_level(&wiz1_level);
    key("wizardTower2"), value_level(&wiz2_level);
    key("wizardTower3"), value_level(&wiz3_level);
    end_map();
    field_str("planeBubbleTraversal", plane_bubble_up() ? "forward" : "reverse");
    key("invocationPosition");
    if (svi.inv_pos.x)
        value_coord(svi.inv_pos.x, svi.inv_pos.y);
    else
        value_null();
    end_map();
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
    begin_map();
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
        begin_map();
        key("level"), value_level(&lev);
        key("address"), put_level_address(&lev);
        field_bool("visited", visited);
        field_bool("partExists", has_part);
        field_str("annotation", ms ? ms->custom : (char *) 0);
        end_map();
    }
    end_map();
}

/* ---- 11.2: knowledge ---------------------------------------------------- */

static void
put_knowledge(void)
{
    int i;
    mapseen *ms;

    key("knowledge");
    begin_map();
    key("objectDiscoveries");
    begin_list();
    for (i = 0; i < NUM_OBJECTS; i++)
        if (svd.disco[i])
            value_str(object_key(svd.disco[i]));
    end_list();
    key("objectTypeKnowledge");
    begin_map();
    for (i = 0; i < NUM_OBJECTS + ext_nobjs; i++) {
        if (i < NUM_OBJECTS && !OBJ_NAME(objects[i]))
            continue; /* an appearance-only slot */
        key(object_key(i));
        begin_map();
        field_bool("nameKnown", objects[i].oc_name_known);
        field_bool("encountered", objects[i].oc_encountered);
        field_str("userName", objects[i].oc_uname);
        put_price_bounds(i);
        end_map();
    }
    end_map();
    key("levelOverview");
    begin_map();
    for (ms = svm.mapseenchn; ms; ms = ms->next)
        put_level_memory(ms);
    end_map();
    key("eggKnowledge");
    begin_map();
    for (i = LOW_PM; i < NUMMONS; i++)
        if (svm.mvitals[i].mvflags & MV_KNOWS_EGG)
            field_bool(monster_key(i), TRUE);
    end_map();
    key("extensions"), begin_map(), end_map();
    end_map();
}

/* ---- 11.3: progress ----------------------------------------------------- */

extern void livesnap_artifact_bits(int, boolean *); /* artifact.c: the 9 bits */
extern int livesnap_artifact_discovered(int);       /* artidisco[i], or 0 */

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
    begin_map();
    key("quest");
    begin_map();
    field_bool("firstHomeReached", svq.quest_status.first_start);
    field_bool("metLeader", svq.quest_status.met_leader);
    field_int("readinessRejections", svq.quest_status.not_ready);
    field_bool("leaderAngry", svq.quest_status.pissed_off);
    field_bool("questAssigned", svq.quest_status.got_quest);
    field_bool("leaderKilled", svq.quest_status.killed_leader);
    field_bool("firstLocateReached", svq.quest_status.first_locate);
    field_bool("metIntermediary", svq.quest_status.met_intermed);
    field_bool("finalQuestAssigned", svq.quest_status.got_final);
    field_int("goalVisits", svq.quest_status.made_goal);
    field_bool("metNemesis", svq.quest_status.met_nemesis);
    field_bool("nemesisKilled", svq.quest_status.killed_nemesis);
    field_bool("fightingNemesis", svq.quest_status.in_battle);
    field_bool("cheatingDetected", svq.quest_status.cheater);
    field_bool("touchedArtifact", svq.quest_status.touched_artifact);
    field_bool("offeredArtifact", svq.quest_status.offered_artifact);
    field_bool("receivedThanks", svq.quest_status.got_thanks);
    field_str("leaderGender", LSK_GENDER[svq.quest_status.ldrgend & 3]);
    field_str("nemesisGender", LSK_GENDER[svq.quest_status.nemgend & 3]);
    field_str("deityGender", LSK_GENDER[svq.quest_status.godgend & 3]);
    field_bool("leaderDead", svq.quest_status.leader_is_dead);
    key("leader");
    if (svq.quest_status.leader_m_id)
        value_id("monster", svq.quest_status.leader_m_id);
    else
        value_null();
    end_map();
    key("artifacts");
    begin_map();
    for (i = 1; i <= NROFARTIFACTS + ext_narts; i++) {
        boolean bits[9];
        int b;

        livesnap_artifact_bits(i, bits);
        key(ls_artifact_key(i));
        begin_map();
        for (b = 0; b < 9; b++)
            field_bool(bit_names[b], bits[b]);
        end_map();
    }
    end_map();
    key("artifactDiscoveryOrder");
    begin_list();
    for (i = 0; livesnap_artifact_discovered(i); i++)
        value_str(ls_artifact_key(livesnap_artifact_discovered(i)));
    end_list();
    key("monsterVitality");
    begin_map();
    for (i = LOW_PM; i < NUMMONS + ext_nmons; i++) {
        struct mvitals *mv = &svm.mvitals[i];

        key(monster_key(i));
        begin_map();
        field_int("born", mv->born);
        field_int("died", mv->died);
        field_bool("genocided", mv->mvflags & G_GENOD);
        field_bool("extinct", mv->mvflags & G_EXTINCT);
        field_bool("seenClose", mv->seen_close);
        field_bool("photographed", mv->photographed);
        end_map();
    }
    end_map();
    /* by their place in the oracle file (rumors.c livesnap_oracle_index) */
    key("remainingOracles");
    begin_list();
    if (svo.oracle_cnt && svo.oracle_loc)
        for (i = 0; i < (int) svo.oracle_cnt; i++)
            value_str(oracle_key(livesnap_oracle_index(i)));
    end_list();
    field_str("castleTune", svt.tune);
    key("immediateKiller");
    if (*svk.killer.name) {
        begin_map();
        field_str("format", formats[svk.killer.format % 3]);
        field_str("name", svk.killer.name);
        end_map();
    } else {
        value_null();
    }
    key("delayedKillers");
    begin_list();
    for (k = svk.killer.next; k; k = k->next) {
        begin_map();
        field_str("property", table_entry(LSK_PROPERTY, LSK_PROPERTY_N, k->id));
        field_str("format", formats[k->format % 3]);
        field_str("name", k->name);
        end_map();
    }
    end_list();
    key("extensions"), begin_map(), end_map();
    end_map();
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

    key(object_key(i));
    begin_map();
    field_str("unidentifiedDescription", descr);
    field_str("color", table_entry(LSK_COLOR, LSK_COLOR_N, oc->oc_color));
    field_str("material", table_entry(LSK_MATERIAL, LSK_MATERIAL_N, oc->oc_material));
    field_bool("tough", oc->oc_tough);
    if (!appearance) {
        field_int("generationProbability", oc->oc_prob);
        field_str("directionBehavior", direction_key(i));
    }
    key("descriptionSource");
    if (oc->oc_descr_idx != i && i < NUM_OBJECTS)
        value_str(object_key(oc->oc_descr_idx));
    else
        value_null();
    end_map();
}

static void
put_static_overlays(void)
{
    struct fruit *f;
    int i;

    key("staticOverlays");
    begin_map();
    key("fruits");
    begin_list();
    for (f = gf.ffruit; f; f = f->nextf) {
        begin_map();
        key("id"), value_id("fruit", f->fid);
        field_str("name", f->fname);
        end_map();
    }
    end_list();
    key("objectDefinitions");
    begin_map();
    for (i = 0; i < NUM_OBJECTS + ext_nobjs; i++)
        if (i >= NUM_OBJECTS || OBJ_NAME(objects[i]))
            put_overlay(i, FALSE);
    end_map();
    key("appearanceDefinitions");
    begin_map();
    for (i = 0; i < NUM_OBJECTS; i++)
        if (!OBJ_NAME(objects[i]))
            put_overlay(i, TRUE);
    end_map();
    key("extensions"), begin_map(), end_map();
    end_map();
}

/* ---- 12.1: command context ---------------------------------------------- */


static void
put_command_context(void)
{
    struct context_info *c = &svc.context;
    struct livesnap_statics *st = livesnap_statics();
    struct _cmd_queue *q;
    char b[8];

    key("commandContext");
    begin_map();
    field_int("wizardCount", c->no_of_wizards);
    field_str("runMode", valkey(LSK_RUN, c->run));
    key("startingPet");
    if (c->startingpet_mid)
        value_id("monster", c->startingpet_mid);
    else
        value_null();
    key("startingPetSpecies");
    if (c->startingpet_typ != NON_PM && c->startingpet_mid)
        value_str(monster_key(c->startingpet_typ));
    else
        value_null();
    key("currentFruit");
    if (c->current_fruit)
        value_id("fruit", c->current_fruit);
    else
        value_null();
    field_int("mysteriousForceCounter", c->mysteryforce);
    field_int("randomizedEscapeIntroducer", c->rndencode);
    field_int("warningLevel", c->warnlevel);
    field_int64("nextAttributeCheckMove", c->next_attrib_check);
    field_int64("nextClairvoyanceMove", c->seer_turn);
    field_int64("lastSnickersneeMove", c->snickersnee_turn);
    field_int64("lastStethoscopeMove", c->stethoscope_seq);
    field_int("makeObjectTrapWarningCount", st->mkobj_trap_warnings);
    field_bool("travel", c->travel);
    field_bool("firstTravelStep", c->travel1);
    field_bool("forceFight", c->forcefight);
    field_bool("suppressPickup", c->nopick);
    field_bool("madeAmulet", c->made_amulet);
    field_bool("monstersMoving", c->mon_moving);
    field_bool("heroMovesThisCycle", TRUE);
    field_bool("movementInProgress", c->mv);
    field_bool("objectBypassesPresent", c->bypasses);
    field_bool("doorOpenedThisMonsterTurn", c->door_opened);
    field_bool("resumeWish", c->resume_wish);
    field_int64("tipsShown", c->tips);
    field_str("jingle", c->jingle);
    key("digging");
    begin_map();
    field_int("effort", c->digging.effort);
    key("level");
    if (c->digging.level.dlevel > 0)
        value_level(&c->digging.level);
    else
        value_null();
    field_coord("position", c->digging.pos.x, c->digging.pos.y);
    field_int64("lastDigMove", c->digging.lastdigtime);
    field_bool("down", c->digging.down);
    field_bool("chewing", c->digging.chew);
    field_bool("warned", c->digging.warned);
    field_bool("quiet", c->digging.quiet);
    end_map();
    put_lock_attempt();
    key("tin");
    begin_map();
    key("object"), value_object_ref(c->tin.tin);
    field_int("usedTurns", c->tin.usedtime);
    field_int("requiredTurns", c->tin.reqtime);
    end_map();
    key("spellbook");
    begin_map();
    key("object"), value_object_ref(c->spbook.book);
    field_int("remainingDelay", c->spbook.delay);
    end_map();
    key("takeoff");
    begin_map();
    field_int64("remainingMask", c->takeoff.mask);
    field_int64("currentMask", c->takeoff.what);
    field_int("remainingDelay", c->takeoff.delay);
    field_bool("cancelledPuttingOn", c->takeoff.cancelled_don);
    field_str("verb", c->takeoff.disrobing);
    end_map();
    key("meal");
    begin_map();
    key("object"), value_object_ref(c->victual.piece);
    field_int("usedTurns", c->victual.usedtime);
    field_int("requiredTurns", c->victual.reqtime);
    field_int("nutritionPerTurnCode", c->victual.nmod);
    field_bool("couldChoke", c->victual.canchoke);
    field_bool("fullWarningGiven", c->victual.fullwarn);
    field_bool("eating", c->victual.eating);
    field_bool("resetAtTurnEnd", c->victual.doreset);
    end_map();
    key("engraving");
    begin_map();
    field_str("text", c->engraving.text);
    field_int("nextCharacterIndex", c->engraving.nextc
                                 ? (int) (c->engraving.nextc - c->engraving.text)
                                 : 0);
    /* a finger is no object (engrave.c's &hands_obj) */
    key("stylus"), value_object_ref(c->engraving.stylus == &hands_obj
                                ? (struct obj *) 0 : c->engraving.stylus);
    field_str("type", engraving_types[c->engraving.type <= 6 ? c->engraving.type : 0][0]
                   ? engraving_types[c->engraving.type] : "none");
    field_coord("position", c->engraving.pos.x, c->engraving.pos.y);
    field_int("actionCount", c->engraving.actionct);
    end_map();
    key("warningTarget");
    begin_map();
    put_trait_set("objectTraits", c->warntype.obj);
    put_trait_set("polymorphedTraits", c->warntype.polyd);
    key("species");
    if (c->warntype.species)
        value_str(monster_key(monsndx(c->warntype.species)));
    else
        value_null();
    end_map();
    key("polearm");
    begin_map();
    key("lastTarget"), value_monster_ref(c->polearm.hitmon);
    end_map();
    key("splitObjects");
    begin_map();
    key("parent");
    if (c->objsplit.parent_oid)
        value_id("object", c->objsplit.parent_oid);
    else
        value_null();
    key("child");
    if (c->objsplit.child_oid)
        value_id("object", c->objsplit.child_oid);
    else
        value_null();
    end_map();
    key("tribute");
    begin_map();
    field_bool("enabled", c->tribute.enabled);
    field_bool("bookStocked", c->tribute.bookstock);
    field_bool("deathNoticed", c->tribute.Deathnotice);
    end_map();
    key("novel");
    begin_map();
    key("object");
    if (c->novel.id)
        value_id("object", c->novel.id);
    else
        value_null();
    field_int("passageCount", c->novel.count);
    key("passageIndices");
    begin_list();
    {
        int i;

        for (i = 0; i < c->novel.count && i < 30; i++)
            value_int(c->novel.pasg[i]);
    }
    end_list();
    end_map();
    key("achievementTracking");
    begin_map();
    put_prize("minesPrize", c->achieveo.mines_prize_oid,
              c->achieveo.mines_prize_otyp);
    put_prize("sokobanPrize", c->achieveo.soko_prize_oid,
              c->achieveo.soko_prize_otyp);
    put_prize("castlePrize", c->achieveo.castle_prize_old,
              c->achieveo.castle_prize_otyp);
    field_bool("minetownReached", c->achieveo.minetn_reached);
    end_map();
    key("lifeLists");
    begin_map();
    field_int64("seenUpClose", c->lifelist.total_seen_upclose);
    field_int64("photographed", c->lifelist.total_photographed);
    end_map();
    key("repeatCommand");
    begin_list();
    for (q = gc.command_queue[CQ_REPEAT]; q; q = q->next) {
        begin_map();
        switch (q->typ) {
        case CMDQ_KEY:
            field_str("kind", "key");
            b[0] = q->key, b[1] = 0;
            field_str("character", b);
            break;
        case CMDQ_EXTCMD:
            field_str("kind", "command");
            field_str("command", q->ec_entry ? q->ec_entry->ef_txt : "");
            break;
        case CMDQ_DIR:
            field_str("kind", "direction");
            key("direction");
            begin_map();
            field_int("dx", q->dirx), field_int("dy", q->diry), field_int("dz", q->dirz);
            end_map();
            break;
        case CMDQ_USER_INPUT:
            field_str("kind", "user input");
            break;
        case CMDQ_INT:
            field_str("kind", "integer");
            field_int("value", q->intval);
            break;
        }
        end_map();
    }
    end_list();
    key("lastPushedBoulder");
    if (st->last_boulder_oid)
        value_id("object", st->last_boulder_oid);
    else
        value_null();
    field_int64("lastBoulderPushMessageMove", st->last_boulder_move);
    field_int64("lastMonsterCombatNoiseMove", st->noise_move);
    field_bool("lastMonsterCombatNoiseWasFar", st->noise_far);
    field_int64("lastWarningWailMove", st->wail_move);
    field_int64("lastShopkeeperFollowMessageMove", st->shk_follow_move);
    field_coord("lastHitPosition", gb.bhitpos.x, gb.bhitpos.y);
    field_bool("lastMonsterCorpseDestroyed", gd.disintegested);
    key("savedMealHungerCategory");
    if (st->saved_hunger_category >= 0)
        value_str(hunger_key(st->saved_hunger_category));
    else
        value_null();
    field_int64("lastShopkeeperPickComplaintMove", st->pick_complaint_move);
    field_bool("deferredDecorPending", st->deferred_decor);
    /* align_shift()'s cache, read only in the move it was made (FIELDS.md
       12.1: a cache from an earlier move is written as move 0, no level) */
    if (livesnap_align_oldmoves == svm.moves) {
        field_int64("monsterAlignmentCacheMove", livesnap_align_oldmoves);
        key("monsterAlignmentCacheSpecialLevel");
        value_level(livesnap_align_lev ? &livesnap_align_lev->dlevel : (d_level *) 0);
    } else {
        field_int64("monsterAlignmentCacheMove", 0);
        field_null("monsterAlignmentCacheSpecialLevel");
    }
    field_str("lastReportedBurden", table_entry(LSK_BURDEN, LSK_BURDEN_N, go.oldcap));
    field_int("inventoryLetterCursor", gl.lastinvnr);
    key("rememberedTravelTarget");
    if (iflags.travelcc.x > 0)
        value_coord(iflags.travelcc.x, iflags.travelcc.y);
    else
        value_null();
    field_int("unsafeWaitWarningCount", st->unsafe_wait_count);
    field_int("unsafeSearchWarningCount", st->unsafe_search_count);
    key("extensions"), begin_map(), end_map();
    end_map();
}

/* ---- 12.2: history ------------------------------------------------------ */

extern int livesnap_message_history(const char ***texts, long **moves, int *count,
                               boolean *wrapped);   /* topl.c */
extern long livesnap_toplines_move(void);

static void
put_message(const char *text, long move)
{
    begin_map();
    field_str("text", text);
    if (move >= 0)
        field_int64("move", move);
    else
        field_null("move");
    end_map();
}

static void
put_history(void)
{
    const char **texts;
    long *moves;
    int i, n;
    boolean wrapped;
    struct gamelog_line *gl_;
    struct livesnap_statics *st = livesnap_statics();

    key("history");
    begin_map();
    (void) livesnap_message_history(&texts, &moves, &n, &wrapped);
    key("messages");
    begin_list();
    for (i = 0; i < n; i++)
        put_message(texts[i], moves[i]);
    end_list();
    key("pendingMessage");
    if (*gt.toplines)
        put_message(gt.toplines, livesnap_toplines_move());
    else
        value_null();
    field_int("messageRecallOffset", st->msg_recall_offset);
    field_bool("oldestAtNextWrite", wrapped);
    field_str("repeatSuppressionMessage", gp.prevmsg);
    field_str("lastMessageKind", st->last_msg_kind);
    key("lastHidingMonster");
    if (st->last_hider)
        value_id("monster", st->last_hider);
    else
        value_null();
    field_bool("whatDoesIntroShown", st->whatdoes_intro);
    field_bool("versionInformationInitialized", st->version_initialized);
    field_bool("simpleOptionsHelpEnabled", st->simple_options_help);
    field_int("warningArtifactVisibleMonsterCount", st->warn_artifact_count);
    field_int("autoSelectHintWithoutConfirmationCount", st->autoselect_hint1);
    field_int("autoSelectHintWithConfirmationCount", st->autoselect_hint2);
    field_int64("returningWeaponMessageCooldownMove", st->returning_weapon_move);
    field_int64("elementalSiegeMessageCooldownMove", st->siege_move);
    field_str("nextCleaverSweepDirection", st->cleaver_clockwise ? "clockwise"
                                                          : "counterclockwise");
    field_str("pendingDelayedShapeChange", st->delayed_shape == 1 ? "polymorph"
                                    : st->delayed_shape == 2 ? "lycanthropy"
                                    : "none");
    field_int64("lastCannibalismCheckMove", st->cannibal_move);
    field_str("lastMentionedDecor", table_entry(LSK_TERRAIN, LSK_TERRAIN_N, st->last_decor));
    key("gameLog");
    begin_list();
    for (gl_ = gg.gamelog; gl_; gl_ = gl_->next) {
        const struct ls_valkey *a;

        begin_map();
        field_int64("move", gl_->turn);
        field_str("text", gl_->text);
        key("attributes");
        begin_list();
        for (a = LSK_GAMELOG; a->key; a++)
            if (gl_->flags & a->value)
                value_str(a->key);
        end_list();
        end_map();
    }
    end_list();
    key("wishHistory");
    begin_list();
    for (i = 0; i < st->nwishes; i++)
        value_str(st->wishes[i]);
    end_list();
    end_map();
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
        field_null("sellPriceMinimumSeen");
        field_null("sellPriceMaximumSeen");
    } else {
        field_int64("sellPriceMinimumSeen", oc->oc_sell_minseen);
        field_int64("sellPriceMaximumSeen", oc->oc_sell_maxseen);
    }
    if (oc->oc_buy_minseen > oc->oc_buy_maxseen) {
        field_null("buyPriceMinimumSeen");
        field_null("buyPriceMaximumSeen");
    } else {
        field_int64("buyPriceMinimumSeen", oc->oc_buy_minseen);
        field_int64("buyPriceMaximumSeen", oc->oc_buy_maxseen);
    }
}

static void
put_level_memory(mapseen *ms)
{
    int i;
    static const char *const msalign[] = { 0, "chaotic", "neutral", "lawful" };

    key(level_name(ledger_no(&ms->lev)));
    begin_map();
    key("level"), value_level(&ms->lev);
    key("features");
    begin_map();
    field_int("fountains", ms->feat.nfount);
    field_int("sinks", ms->feat.nsink);
    field_int("altars", ms->feat.naltar);
    field_int("thrones", ms->feat.nthrone);
    field_int("graves", ms->feat.ngrave);
    field_int("trees", ms->feat.ntree);
    field_int("water", ms->feat.water);
    field_int("lava", ms->feat.lava);
    field_int("ice", ms->feat.ice);
    field_int("shops", ms->feat.nshop);
    field_int("temples", ms->feat.ntemple);
    field_str("altarAlignment", msalign[ms->feat.msalign & 3]);
    key("shopType");
    if (!ms->feat.shoptype)
        value_null();
    else if (ms->feat.shoptype == SHOPBASE - 1)
        value_str("untended");
    else
        value_str(table_entry(LSK_ROOMTYPE, LSK_ROOMTYPE_N, ms->feat.shoptype));
    end_map();
    key("flags");
    begin_map();
    field_bool("notReachable", ms->flags.notreachable);
    field_bool("forgotten", ms->flags.forgot);
    field_bool("knownBones", ms->flags.knownbones);
    field_bool("oracle", ms->flags.oracle);
    field_bool("sokobanSolved", ms->flags.sokosolved);
    field_bool("bigRoom", ms->flags.bigroom);
    field_bool("castle", ms->flags.castle);
    field_bool("castleTuneKnown", ms->flags.castletune);
    field_bool("valley", ms->flags.valley);
    field_bool("sanctum", ms->flags.msanctum);
    field_bool("ludios", ms->flags.ludios);
    field_bool("rogueLevel", ms->flags.roguelevel);
    field_bool("questSummons", ms->flags.quest_summons);
    field_bool("questing", ms->flags.questing);
    field_bool("vibratingSquare", ms->flags.vibrating_square);
    end_map();
    field_str("customName", ms->custom);
    key("rooms");
    begin_list();
    for (i = 0; i < SIZE(ms->msrooms); i++)
        if (ms->msrooms[i].seen || ms->msrooms[i].untended) {
            begin_map();
            key("room"), value_id("room", i);
            field_bool("seen", ms->msrooms[i].seen);
            field_bool("untended", ms->msrooms[i].untended);
            end_map();
        }
    end_list();
    key("finalRestingPlaces");
    begin_list();
    {
        struct cemetery *c;

        for (c = ms->final_resting_place; c; c = c->next) {
            begin_map();
            field_str("who", c->who);
            field_str("deathReason", c->how);
            field_str("deathDatetime", c->when);
            field_coord("position", c->frpx, c->frpy);
            field_bool("known", c->bonesknown);
            end_map();
        }
    }
    end_list();
    key("knownBranch");
    if (ms->br)
        value_id("branch", ms->br->id);
    else
        value_null();
    end_map();
}

static const char *
oracle_key(int j)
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
    begin_list();
    for (t = LSK_MIGR_TRAIT; t->key; t++)
        if (mask & (unsigned long) t->value)
            value_str(t->key);
    end_list();
}

static void
put_prize(const char *k, unsigned oid, int otyp)
{
    char kt[64];

    key(k);
    if (oid)
        value_id("object", oid);
    else
        value_null();
    Sprintf(kt, "%sType", k);
    key(kt);
    if (oid)
        value_str(object_key(otyp));
    else
        value_null();
}

static void
put_lock_attempt(void)
{
    struct xlock_s *x = &gx.xlock;

    key("lockAttempt");
    if (!x->box && !x->door && !x->usedtime) {
        value_null();
        return;
    }
    begin_map();
    field_int("usedTurns", x->usedtime);
    field_int("successChance", x->chance);
    field_bool("magicKey", x->magic_key);
    key("method");
    begin_map();
    if (x->picktyp == SKELETON_KEY || x->picktyp == LOCK_PICK
        || x->picktyp == CREDIT_CARD) {
        field_str("kind", "picking");
        field_str("tool", x->picktyp == SKELETON_KEY ? "skeleton key"
                   : x->picktyp == LOCK_PICK ? "lock pick" : "credit card");
    } else {
        field_str("kind", "forcing");
        field_str("force", x->picktyp ? "blade" : "blunt");
    }
    end_map();
    key("box"), value_object_ref(x->box);
    key("door");
    if (x->door)
        value_coord(x->door - &levl[0][0] >= 0
                    ? (int) ((x->door - &levl[0][0]) / ROWNO) : 0,
                (int) ((x->door - &levl[0][0]) % ROWNO));
    else
        value_null();
    end_map();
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
    begin_map();
    key("$ref");
    value_str(b);
    end_map();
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
    begin_map();
    field_str("format", "nethack-livesnap-global-1");
    field_int("schemaVersion", 1);
    key("ruleset");
    begin_map();
    field_str("name", "NetHack"), field_str("version", "5.0.0"), field_str("variant", "upstream");
    end_map();
    field_str("partId", "global");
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
    begin_map();
    key("monsters");
    begin_map();
    for (m = gm.migrating_mons; m; m = m->nmon)
        put_monster_entry(m);
    end_map();
    key("objects");
    begin_map();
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
    end_map();
    /* 10.3: every timer, the live ones and then each other level's */
    key("timers");
    begin_map();
    for (t = gt.timer_base; t; t = t->next)
        put_timer(t);
    for (l = 1; l < MAXLINFO; l++)
        if (inactive_level(l))
            raw_list(stored[l].timers);
    end_map();
    key("lightSources");
    begin_map();
    for (ls = gl.light_base; ls; ls = ls->next)
        if (!strcmp(light_part(ls), "global"))
            put_light_source(ls, TRUE);
    end_map();
    end_map();
    key("ordering");
    begin_map();
    key("migratingMonsters");
    begin_list();
    for (m = gm.migrating_mons; m; m = m->nmon)
        value_id("monster", m->m_id);
    end_list();
    key("migratingObjects");
    begin_list();
    for (o = gm.migrating_objs; o; o = o->nobj)
        value_id("object", o->o_id);
    end_list();
    key("billObjects");
    begin_list();
    for (o = gb.billobjs; o; o = o->nobj)
        value_id("object", o->o_id);
    for (l = 1; l < MAXLINFO; l++)
        if (inactive_level(l))
            raw_list(stored[l].bill_ids);
    end_list();
    key("followersInTransit"), begin_list(), end_list();
    /* 10.2: the live light list, each by its own part, then each other
       level's list */
    key("lightSources");
    begin_list();
    for (ls = gl.light_base; ls; ls = ls->next)
        put_light_ref(ls);
    for (l = 1; l < MAXLINFO; l++)
        if (inactive_level(l))
            raw_list(stored[l].light_refs);
    end_list();
    end_map();
    key("scheduler");
    begin_map();
    key("timerQueue");
    begin_list();
    for (t = gt.timer_base; t; t = t->next)
        value_id("timer", (long) t->tid);
    for (l = 1; l < MAXLINFO; l++)
        if (inactive_level(l))
            raw_list(stored[l].timer_ids);
    end_list();
    key("extensions"), begin_map(), end_map();
    end_map();
    put_command_context();
    put_history();
    put_static_overlays();
    key("scriptState");
    begin_map();
    field_str("kind", "upstream-5.0.0");
    key("data");
    begin_map();
    key("callbacks");
    begin_map();
    key("commandBefore"), begin_list(), end_list();
    key("levelEnter"), begin_list(), end_list();
    key("levelLeave"), begin_list(), end_list();
    key("endTurn"), begin_list(), end_list();
    end_map();
    field_bool("tutorialTransitionAvailable", TRUE);
    field_bool("questTextLoaded", livesnap_quest_text_loaded());
    end_map();
    end_map();
    key("extensions"), begin_map(), end_map(); /* js/livesnap.js: modules */
    end_map();
}

static void
put_timer(timer_element *t)
{
    char b[32];

    Sprintf(b, "timer:%lu", t->tid);
    key(b);
    begin_map();
    field_str("id", b);
    field_int64("deadline", t->timeout);
    field_str("kind", valkey(LSK_TIMERKIND, t->kind));
    field_str("action", table_entry(LSK_TIMER_ACTION, LSK_TIMER_ACTION_N, t->func_index));
    key("target");
    if (t->kind == TIMER_OBJECT) {
        value_object_ref(t->arg.a_obj);
    } else {
        begin_map();
        field_str("level", level_part);
        field_coord("position", (int) ((t->arg.a_long >> 16) & 0xffff),
           (int) (t->arg.a_long & 0xffff));
        end_map();
    }
    key("extensions"), begin_map(), end_map();
    end_map();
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
    begin_map();
    field_str("kind", "swallow");
    field_str("species", monster_key((glyph - GLYPH_SWALLOW_OFF) >> 3));
    field_str("symbol", table_entry(LSK_MAPSYM, LSK_MAPSYM_N,
                     S_sw_tl + glyph_to_swallow(glyph)));
    end_map();
}

static void
put_presentation(void)
{
    coordxy x, y;
    long shown;

    begin_map();
    field_str("format", "nethack-livesnap-presentation-1");
    field_int("schemaVersion", 1);
    field_str("partId", "presentation");
    key("terminal");
    begin_map();
    field_int("columns", 80), field_int("rows", 24);
    end_map();
    key("messageWindow");
    begin_map();
    key("currentMessages");
    begin_list();
    if (ttyDisplay->toplin != TOPLINE_EMPTY)
        value_str(message_window_text());
    end_list();
    field_bool("requiresAcknowledgement", ttyDisplay->toplin == TOPLINE_NEED_MORE);
    key("stagedMessages");
    begin_list();
    if (*gt.toplines)
        value_str(gt.toplines);
    end_list();
    end_map();
    key("displayOptions");
    begin_map();
    field_str("primarySymbolSet", gs.symset[PRIMARYSET].name);
    end_map();
    key("drawnGlyphs");
    begin_list();
    for (y = 0; y < ROWNO; y++)
        for (x = 1; x < COLNO; x++)
            if (gg.gbuf[y][x].glyphinfo.glyph != levl[x][y].glyph) {
                begin_map();
                field_int("x", x), field_int("y", y);
                key("glyph"), put_drawn_glyph(gg.gbuf[y][x].glyphinfo.glyph);
                end_map();
            }
    end_list();
    /* the turn the status line shows, when a run's last step left it
       behind (moveloop() skips the time update while running) */
    shown = gb.blstats[gn.now_or_before_idx][BL_TIME].a.a_long;
    if (flags.time && shown != svm.moves)
        field_int64("statusTimeShown", shown);
    end_map();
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

    begin_list();
    for (i = 0; i < svn.nroom; i++)
        value_id("room", room_index(&svr.rooms[i]));
    for (i = 0; i < gn.nsubroom; i++)
        value_id("room", room_index(&gs.subrooms[i]));
    end_list();
}

extern boolean livesnap_timer_is_local(timer_element *);   /* timeout.c */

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
        if (livesnap_timer_is_local(t))
            put_timer(t);
    sl->timers = take_output(start);
    need_comma[0] = 0;
    for (t = gt.timer_base; t; t = t->next)
        if (livesnap_timer_is_local(t))
            value_id("timer", (long) t->tid);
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
        value_id("object", o->o_id);
    sl->bill_ids = take_output(start);
    sl->ledger = l;
    leaving = FALSE;
}

/* livesnap-import.c: an imported level, as its file will have it */
void
livesnap_capture_level(long moves)
{
    capture_level(moves);
}

/* goto_level(): keep the level being left, as savelev() will write it:
   without the dead monsters and deleted objects it purges first, and with
   its priests' temple-entry moves forgotten */
void
livesnap_leave_level(void)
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
livesnap_shift_pet_times(long delta)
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
livesnap_restored_level(xint8 ledger)
{
    d_level here = u.uz, there;
    struct monst *shk;

    there.dnum = ledger_to_dnum(ledger);
    there.dlevel = ledger_to_dlev(ledger);
    rebase_destinations(&here, &there);
    livesnap_shift_pet_times(svo.omoves - svm.moves);
    u.uz = there;
    for (shk = fmon; shk; shk = shk->nmon)
        if (shk->isshk)
            set_residency(shk, FALSE);
    capture_level(svo.omoves);
    for (shk = fmon; shk; shk = shk->nmon)
        if (shk->isshk)
            set_residency(shk, TRUE);
    u.uz = here;
    livesnap_shift_pet_times(svm.moves - svo.omoves);
    rebase_destinations(&there, &here);
}

/* ---- the bundle --------------------------------------------------------- */

/* manifest.levels is in string order of the ids (FIELDS.md 2.1):
   "level:10" before "level:2" */
static int
by_level_id(const genericptr_t a, const genericptr_t b)
{
    char x[16], y[16];

    Sprintf(x, "%d", *(const int *) a);
    Sprintf(y, "%d", *(const int *) b);
    return strcmp(x, y);
}

EMSCRIPTEN_KEEPALIVE const char *
livesnap_export(void)
{
    int l, i, nkept, kept[MAXLINFO], cur = ledger_no(&u.uz);
    char b[64];

    olen = 0;
    emit("");
    jdepth = 0, need_comma[0] = 0, after_key = FALSE;
    Sprintf(level_part, "level:%d", cur);
    begin_map();
    field_str("format", "nethack-livesnap-bundle-1");
    field_int("schemaVersion", 1);
    key("manifest");
    begin_map();
    field_str("format", "nethack-livesnap-manifest-1");
    field_int("schemaVersion", 1);
    field_str("profile", "continuous");
    key("ruleset");
    begin_map();
    field_str("name", "NetHack"), field_str("version", "5.0.0"), field_str("variant", "upstream");
    end_map();
    field_str("gameId", "game:teleport");
    field_int64("generation", svm.moves);
    key("checkpoint");
    begin_map();
    field_str("kind", "top-level-command-boundary");
    field_int64("moves", svm.moves);
    field_int64("inputSequence", svm.moves);
    field_int64("turnSequence", svm.moves);
    end_map();
    field_str("currentLevel", level_part);
    key("global");
    begin_map();
    field_str("partId", "global"), field_str("format", "nethack-livesnap-global-1");
    end_map();
    key("levels");
    begin_list();
    for (nkept = 0, l = 1; l < MAXLINFO; l++)
        if (l == cur || ((svl.level_info[l].flags & LFILE_EXISTS)
                         && stored[l].doc))
            kept[nkept++] = l;
    qsort(kept, nkept, sizeof kept[0], by_level_id);
    for (i = 0; i < nkept; i++) {
        l = kept[i];
        Sprintf(b, "level:%d", l);
        begin_map();
        field_str("levelId", b);
        key("part");
        begin_map();
        field_str("partId", b), field_str("format", "nethack-livesnap-level-1");
        end_map();
        key("roomOrder");
        if (l == cur) {
            put_room_order();
        } else {
            emit_separator();
            emit(stored[l].room_order);
        }
        end_map();
    }
    end_list();
    key("presentation");
    begin_map();
    field_str("partId", "presentation");
    field_str("format", "nethack-livesnap-presentation-1");
    end_map();
    key("requirements"), begin_list(), end_list(); /* js/livesnap.js */
    key("extensions"), begin_map(), end_map();
    end_map();
    key("parts");
    begin_map();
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
            emit_separator();
            emit(stored[l].doc);
        }
    key("presentation");
    put_presentation();
    end_map();
    end_map();
    return out;
}

/* ---- process facts and statics ------------------------------------------ */

/* Function statics a record carries.  The JS build keeps them at file
   scope, here, and each site names its own (eat.c: `#define ate_brains
   livesnap_ate_brains`, and so on). */
long livesnap_ate_brains, livesnap_pickmovetime, livesnap_msgmv, livesnap_do_not_annoy;
long livesnap_align_oldmoves;       /* makemon.c align_shift() */
s_level *livesnap_align_lev;
unsigned livesnap_save_hs;
boolean livesnap_saved_hs, livesnap_clockwise, livesnap_whatdoes_once;
int livesnap_mvl_change;
extern const char *livesnap_wish_history(int); /* zap.c */

static struct livesnap_statics statics;

/* the last message kinds (iflags.last_msg, enum plnmsg_types) */
static const char *const msg_kinds[] = {
    "none", "one item here", "tower of flame", "caught in explosion",
    "enveloped in gas", "object glows", "object name only", "okay do not die",
    "back on ground", "growl", "hide under", "monster removes item",
    "not a specific message"
};

/* Sections 12.1 and 12.2's process facts, from where NetHack keeps them. */
static struct livesnap_statics *
livesnap_statics(void)
{
    struct livesnap_statics *st = &statics;
    struct WinDesc *cw = wins[WIN_MESSAGE];
    const char *w;

    st->mkobj_trap_warnings = gm.mkot_trap_warn_count;
    st->last_boulder_oid = gb.bldrpush_oid;
    st->last_boulder_move = gb.bldrpushtime;
    st->noise_move = gn.noisetime, st->noise_far = gf.far_noise;
    st->wail_move = gw.wailmsg;
    st->shk_follow_move = gf.followmsg;
    st->pick_complaint_move = livesnap_pickmovetime;
    st->returning_weapon_move = livesnap_do_not_annoy;
    st->siege_move = livesnap_msgmv;
    st->cannibal_move = livesnap_ate_brains;
    st->deferred_decor = iflags.defer_decor;
    st->last_decor = iflags.prev_decor;
    st->whatdoes_intro = livesnap_whatdoes_once;
    /* get_lua_version() fills gl.lua_ver the first time #version runs */
    st->version_initialized = gl.lua_ver[0] != 0;
    st->simple_options_help = gs.simple_options_help;
    st->cleaver_clockwise = livesnap_clockwise;
    st->saved_hunger_category = livesnap_saved_hs ? (int) livesnap_save_hs : -1;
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
    st->delayed_shape = livesnap_mvl_change;
    for (st->nwishes = 0; st->nwishes < SIZE(st->wishes)
                          && (w = livesnap_wish_history(st->nwishes)) != 0;
         st->nwishes++)
        Strcpy(st->wishes[st->nwishes], w);
    return st;
}

static unsigned long long
game_seed(void)
{
    const char *s = getenv("NETHACK_SEED");

    return s ? strtoull(s, (char **) 0, 10) : 0ULL;
}

static boolean
plane_bubble_up(void)
{
    return FALSE;
}


/* the text visible in the message window: its rows 0..cury from the
   screen, trailing blanks dropped, joined by newlines (FIELDS.md
   "Presentation and the top line") */
static const char *
message_window_text(void)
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
static void
put_map_descriptions(void)
{
    int i, x, y, sym, color;
    const char *text;

    if (!ext_description_at(0, &x, &y, &text, &sym, &color))
        return;
    key("ai.mazesofmenace.phase2.map-descriptions.v1");
    begin_map();
    key("descriptions");
    begin_list();
    for (i = 0; ext_description_at(i, &x, &y, &text, &sym, &color); i++) {
        begin_map();
        field_coord("position", x, y);
        field_str("text", text);
        if (sym < 0) {
            char g[2];

            g[0] = (char) -sym, g[1] = 0;
            field_str("glyph", g);
        } else if (sym > 0) {
            int k;

            for (k = 0; loadsyms[k].range; k++)
                if (loadsyms[k].range == SYM_PCHAR
                    && loadsyms[k].idx == sym - 1) {
                    field_str("glyph", loadsyms[k].name);
                    break;
                }
        }
        if (color != NO_COLOR) /* the color options' name: "light blue" */
            field_str("color", clr2colorname(color));
        end_map();
    }
    end_list();
    end_map();
}

/* The types the enabled modules added, for the global part's
   ai.mazesofmenace.phase2.modules.v1 extension: {objectTypes, monsterTypes,
   artifactTypes}, each in registration order.  js/livesnap.js adds the
   modules themselves and their saved state, which the JavaScript host
   knows, and the manifest's requirements. */
EMSCRIPTEN_KEEPALIVE const char *
livesnap_module_types(void)
{
    int i, t;

    olen = 0;
    emit("");
    jdepth = 0, need_comma[0] = 0, after_key = FALSE;
    begin_map();
    key("objectTypes");
    begin_list();
    for (i = 0; (t = ext_added_type(0, i)) >= 0; i++) {
        begin_map();
        field_str("key", ext_object_key(t));
        field_str("like", table_entry(LSK_OBJECT, LSK_OBJECT_N, ext_like_otyp(t)));
        end_map();
    }
    end_list();
    key("monsterTypes");
    begin_list();
    for (i = 0; (t = ext_added_type(1, i)) >= 0; i++) {
        begin_map();
        field_str("key", ext_monster_key(t));
        field_str("like", table_entry(LSK_MONSTER, LSK_MONSTER_N, ext_like_mndx(t)));
        end_map();
    }
    end_list();
    key("artifactTypes");
    begin_list();
    for (i = 0; (t = ext_added_type(2, i)) >= 0; i++) {
        begin_map();
        field_str("key", ext_artifact_key(t));
        end_map();
    }
    end_list();
    end_map();
    return out;
}
