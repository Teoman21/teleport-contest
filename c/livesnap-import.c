/* livesnap-import.c — resume a game from a Livesnap record
 * (phase2/state/FIELDS.md).
 *
 * The mirror of c/livesnap.c: each read_* function here takes back what
 * the put_* function of the same name there writes.  A resumed game starts
 * like a restored one (sys/unix/unixmain.c): instead of reading a save
 * file, livesnap_import() rebuilds NetHack's structures from the
 * record, in the order restore.c's dorecover() rebuilds them from a file:
 *
 *   1. the static set-up newgame() does (object and dungeon tables, role,
 *      artifacts), whose shuffles the record then overrides;
 *   2. the global part: hero, inventory, dungeon, knowledge, timers ...;
 *   3. every other level, built in memory and written to its level file
 *      (savelev), as restore does with the levels of a save file;
 *   4. the current level, then restore's closing steps (vision, display);
 *   5. last of all the PRNG states, so the work above draws nothing that
 *      counts.
 *
 * js/livesnap.js puts the record's bundle in a file for this to read and
 * checks the launch config against it first.
 */

#include "hack.h"
#include "isaac64.h"
#include "func_tab.h"
#include "wintty.h"
#include "livesnap-tables.h"
#include "livesnap.h"
#include <emscripten.h>

#define IMPORT_PATH "/nh/livesnap-import.json"

extern void livesnap_set_worm(struct monst *, const coord *, int, long); /* worm.c */

/* ---- JSON reading ------------------------------------------------------ */

/* A parsed value.  Objects keep their members in order; every value
   remembers its span in the source text (a part's text is kept verbatim
   for the exporter's stored levels). */
struct jv {
    char t;              /* 'o' 'a' 's' 'n' 'b' 'z'(null); 0 absent */
    int n;               /* members of an object or array */
    char **keys;         /* object member names */
    struct jv *v;        /* members */
    char *s;             /* string value */
    long long i;         /* number value (integers only in a record) */
    const char *src;     /* source text */
    size_t len;
};

static struct jv absent; /* what a missing member reads as */
static const char *jp;   /* parser position */

static void jparse(struct jv *);

static void
jspace(void)
{
    while (*jp == ' ' || *jp == '\n' || *jp == '\r' || *jp == '\t')
        jp++;
}

static char *
jstring(void)
{
    size_t cap = 32, n = 0;
    char *s = (char *) alloc(cap);

    for (jp++; *jp && *jp != '"'; jp++) {
        int c = (unsigned char) *jp;

        if (c == '\\') {
            c = *++jp;
            if (c == 'n') c = '\n';
            else if (c == 't') c = '\t';
            else if (c == 'r') c = '\r';
            else if (c == 'b') c = '\b';
            else if (c == 'f') c = '\f';
            else if (c == 'u') {
                unsigned u = 0;
                int k;

                for (k = 0; k < 4 && jp[1]; k++) {
                    char h = *++jp;

                    u = u * 16 + (h <= '9' ? h - '0' : (h | 0x20) - 'a' + 10);
                }
                if (u >= 0x80) { /* UTF-8 */
                    if (n + 4 >= cap)
                        s = (char *) realloc(s, cap *= 2);
                    if (u >= 0x800) {
                        s[n++] = (char) (0xe0 | (u >> 12));
                        s[n++] = (char) (0x80 | ((u >> 6) & 0x3f));
                    } else {
                        s[n++] = (char) (0xc0 | (u >> 6));
                    }
                    c = 0x80 | (u & 0x3f);
                } else {
                    c = (int) u;
                }
            }
        }
        if (n + 2 >= cap)
            s = (char *) realloc(s, cap *= 2);
        s[n++] = (char) c;
    }
    if (*jp == '"')
        jp++;
    s[n] = 0;
    return s;
}

static void
jmembers(struct jv *v, char close)
{
    int cap = 0;

    for (jp++, jspace(); *jp && *jp != close; jspace()) {
        if (v->n == cap) {
            cap = cap ? cap * 2 : 4;
            v->v = (struct jv *) realloc(v->v, cap * sizeof *v->v);
            if (close == '}')
                v->keys = (char **) realloc(v->keys, cap * sizeof *v->keys);
        }
        if (close == '}') {
            v->keys[v->n] = jstring();
            jspace();
            if (*jp == ':')
                jp++;
        }
        jparse(&v->v[v->n++]);
        jspace();
        if (*jp == ',')
            jp++;
    }
    if (*jp)
        jp++;
}

static void
jparse(struct jv *v)
{
    memset(v, 0, sizeof *v);
    jspace();
    v->src = jp;
    switch (*jp) {
    case '{':
        v->t = 'o';
        jmembers(v, '}');
        break;
    case '[':
        v->t = 'a';
        jmembers(v, ']');
        break;
    case '"':
        v->t = 's';
        v->s = jstring();
        break;
    case 't':
    case 'f':
        v->t = 'b';
        v->i = (*jp == 't');
        jp += v->i ? 4 : 5;
        break;
    case 'n':
        v->t = 'z';
        jp += 4;
        break;
    default:
        v->t = 'n';
        v->i = strtoll(jp, (char **) &jp, 10);
        if (*jp == '.' || *jp == 'e' || *jp == 'E')
            (void) strtod(jp, (char **) &jp);
        break;
    }
    v->len = (size_t) (jp - v->src);
}

static void
jfree(struct jv *v)
{
    int k;

    for (k = 0; k < v->n; k++) {
        jfree(&v->v[k]);
        if (v->keys)
            free(v->keys[k]);
    }
    free(v->v), free(v->keys), free(v->s);
}

/* member `k` of object `o` */
static struct jv *
json_member(struct jv *o, const char *k)
{
    int i;

    if (o && o->t == 'o')
        for (i = 0; i < o->n; i++)
            if (!strcmp(o->keys[i], k))
                return &o->v[i];
    return &absent;
}

/* element `i` of array `a` */
static struct jv *
json_element(struct jv *a, int i)
{
    return (a && a->t == 'a' && i >= 0 && i < a->n) ? &a->v[i] : &absent;
}

static int
jlen(struct jv *a)
{
    return (a && (a->t == 'a' || a->t == 'o')) ? a->n : 0;
}

/* a number, or an int64 written as a decimal string */
static long long
jnum(struct jv *v)
{
    return v->t == 'n' || v->t == 'b' ? v->i
           : v->t == 's' ? strtoll(v->s, (char **) 0, 10) : 0;
}

static const char *
jstr(struct jv *v)
{
    return v->t == 's' ? v->s : (const char *) 0;
}

/* a copy of a value's source text */
static char *
jtext(struct jv *v)
{
    char *s = (char *) alloc(v->len + 1);

    memcpy(s, v->src, v->len);
    s[v->len] = 0;
    return s;
}

#define get_int(o, k) ((int) jnum(json_member((o), (k))))
#define get_long(o, k) ((long) jnum(json_member((o), (k))))
#define get_bool(o, k) (jnum(json_member((o), (k))) != 0)
#define get_str(o, k) jstr(json_member((o), (k)))
#define get_x(o, k) ((coordxy) jnum(json_element(json_member((o), (k)), 0)))
#define get_y(o, k) ((coordxy) jnum(json_element(json_member((o), (k)), 1)))

/* a hexadecimal u64 word ("u64-lower-hex-16") */
static unsigned long long
jhex(struct jv *v)
{
    return v->t == 's' ? strtoull(v->s, (char **) 0, 16) : 0ULL;
}

/* "<prefix>:<n>" and "...#/entities/<kind>/<prefix>:<n>" references: n */
static long
id_number(struct jv *v)
{
    const char *s = jstr(v), *c;

    if (v->t == 'o')
        s = jstr(json_member(v, "$ref"));
    if (!s || !(c = strrchr(s, ':')))
        return 0;
    return strtol(c + 1, (char **) 0, 10);
}

/* ---- ruleset keys back to C values --------------------------------------- */

static int
key_index_in(const char *const *t, int n, const char *k)
{
    int i;

    if (k)
        for (i = 0; i < n; i++)
            if (t[i] && !strcmp(t[i], k))
                return i;
    return -1;
}

static long
key_value(const struct ls_valkey *t, const char *k, long dflt)
{
    if (k)
        for (; t->key; t++)
            if (!strcmp(t->key, k))
                return t->value;
    return dflt;
}

#define key_index(table, k) key_index_in(table, table##_N, (k))

extern int ext_object_by_id(const char *), ext_monster_by_id(const char *);
extern int ext_artifact_by_key(const char *), ext_like_otyp(int);

static int
otyp_of(const char *k)
{
    if (k && !strncmp(k, "mod:", 4))
        return ext_object_by_id(k + 4);
    return key_index(LSK_OBJECT, k);
}

static int
mndx_of(const char *k)
{
    if (!k)
        return NON_PM;
    if (!strncmp(k, "mod:", 4))
        return ext_monster_by_id(k + 4);
    return key_index(LSK_MONSTER, k);
}

static int
artifact_of(const char *k)
{
    if (!k)
        return 0;
    if (!strncmp(k, "mod:", 4))
        return ext_artifact_by_key(k + 4);
    return key_index(LSK_ARTIFACT, k);
}

static aligntyp
align_of(const char *k)
{
    return (aligntyp) key_value(LSK_ALIGNMENT, k, A_NONE);
}

/* a level reference (level:<ledger>, or an address with levelId) */
static void
level_of(struct jv *v, d_level *lev)
{
    long l = id_number(v->t == 'o' && json_member(v, "levelId")->t ? json_member(v, "levelId") : v);

    if (l > 0 && l < MAXLINFO) {
        lev->dnum = ledger_to_dnum((xint16) l);
        lev->dlevel = ledger_to_dlev((xint16) l);
    } else {
        lev->dnum = lev->dlevel = 0;
    }
}

/* ---- entities by ID ------------------------------------------------------ */

/* Every object and monster of the record, made before any is placed, so a
   reference can be resolved whichever comes first. */
struct idmap {
    unsigned id;
    void *p;
};
static struct idmap *objmap, *monmap;
static int nobjs, nmons, capobjs, capmons;

static void
remember(struct idmap **map, int *n, int *cap, unsigned id, void *p)
{
    if (*n == *cap)
        *map = (struct idmap *) realloc(*map, (*cap = *cap ? *cap * 2 : 64)
                                                  * sizeof **map);
    (*map)[*n].id = id, (*map)[(*n)++].p = p;
}

static void *
recall(struct idmap *map, int n, unsigned id)
{
    int i;

    for (i = 0; i < n; i++)
        if (map[i].id == id)
            return map[i].p;
    return (void *) 0;
}

#define OBJ_BY_ID(id) ((struct obj *) recall(objmap, nobjs, (unsigned) (id)))
#define MON_BY_ID(id) ((struct monst *) recall(monmap, nmons, (unsigned) (id)))

/* ---- 8.2 / 9.8: terrain from its semantic fields ------------------------ */

/* The inverse of livesnap.c's project_flags(): a square's typ, flags and
   horizontal bit from the fields of a cell (`f` reads one by name). */
static void
unproject(struct jv *(*f)(const char *, void *), void *arg, schar *typ,
          int *fl, int *horizontal)
{
    const char *orient = jstr(f("orientation", arg)), *s;
    int t = key_index(LSK_TERRAIN, jstr(f("terrain", arg)));
    int flags = (int) jnum(f("terrainTransitionResidue", arg));
#define flag_set(k) (jnum(f((k), arg)) != 0)

    if (t < 0)
        t = STONE;
    *horizontal = orient && !strcmp(orient, "horizontal");
    if (IS_WALL(t) || t == DBWALL) {
        flags |= (int) jnum(f("wallMode", arg)) & WM_MASK;
        if (flag_set("wallNonDiggable")) flags |= W_NONDIGGABLE;
        if (flag_set("wallNonPassable")) flags |= W_NONPASSWALL;
    } else if (t == SDOOR) {
        flags |= (int) jnum(f("wallMode", arg)) & WM_MASK;
        if ((s = jstr(f("doorState", arg))) && !strcmp(s, "locked"))
            flags |= D_LOCKED;
        if (flag_set("doorTrapped")) flags |= D_TRAPPED;
    } else if (t == DOOR) {
        s = jstr(f("doorState", arg));
        flags |= !s || !strcmp(s, "doorway") ? D_NODOOR
                 : !strcmp(s, "broken") ? D_BROKEN
                 : !strcmp(s, "open") ? D_ISOPEN
                 : !strcmp(s, "locked") ? D_LOCKED : D_CLOSED;
        if (flag_set("doorTrapped")) flags |= D_TRAPPED;
    } else if (t == DRAWBRIDGE_UP || t == DRAWBRIDGE_DOWN) {
        int d = key_index(LSK_DB_DIR, jstr(f("drawbridgeDirection", arg)));

        flags |= (d < 0 ? 0 : d) & DB_DIR;
        flags |= (int) key_value(LSK_DB_SUBSTRATE,
                            jstr(f("drawbridgeSubstrate", arg)), 0);
    } else if (t == ALTAR) {
        flags |= Align2amask(align_of(jstr(f("altarAlignment", arg))));
        if (flag_set("altarShrine")) flags |= AM_SHRINE;
        if (flag_set("altarSanctum")) flags |= AM_SANCTUM;
    } else if (t == STONE || t == IRONBARS) {
        if (flag_set("wallNonDiggable")) flags |= W_NONDIGGABLE;
        if (flag_set("wallNonPassable")) flags |= W_NONPASSWALL;
    } else if (t == TREE) {
        if (flag_set("treeLooted")) flags |= TREE_LOOTED;
        if (flag_set("treeSwarmReleased")) flags |= TREE_SWARM;
        if (flag_set("wallNonDiggable")) flags |= W_NONDIGGABLE;
        if (flag_set("wallNonPassable")) flags |= W_NONPASSWALL;
    } else if (t == SINK) {
        if (flag_set("sinkLootedPudding")) flags |= S_LPUDDING;
        if (flag_set("sinkLootedDishwasher")) flags |= S_LDWASHER;
        if (flag_set("sinkLootedRing")) flags |= S_LRING;
    } else if (t == FOUNTAIN) {
        if (flag_set("fountainLooted")) flags |= F_LOOTED;
        if (flag_set("fountainWarned")) flags |= F_WARNED;
        *horizontal = flag_set("fountainBlessed");
    } else if (t == LADDER) {
        flags |= (int) key_value(LSK_LADDER, jstr(f("ladderDirection", arg)), 0);
    } else if (t == ICE) {
        flags |= (int) key_value(LSK_ICE, jstr(f("iceOrigin", arg)), 0);
    } else if (t == THRONE) {
        if (flag_set("throneLooted")) flags |= T_LOOTED;
    } else if (t == GRAVE) {
        if (flag_set("graveEmpty")) flags |= 1;
        *horizontal = flag_set("graveDisturbed");
    }
#undef FB
    *typ = (schar) t, *fl = flags;
}

static struct jv *
member_of(const char *k, void *o)
{
    return json_member((struct jv *) o, k);
}

/* a TerrainFlagState record (shop damage, a guard's fake corridor) */
static void
read_terrain_flag_state(struct jv *v, schar *typ, int *fl)
{
    int horizontal;

    unproject(member_of, v, typ, fl, &horizontal);
}

/* ---- 7: objects ------------------------------------------------------------ */

/* An object from its record, not yet anywhere (placed by place_objects). */
static struct obj *
read_object(struct jv *r)
{
    struct obj *o = newobj();
    struct jv *c = json_member(r, "condition"), *x = json_member(r, "extra"),
              *um = json_member(r, "unmodeledState"), *carrier;
    int otyp = otyp_of(get_str(r, "type")), like, kind, spe = 0;
    const char *s, *let;
    static const char *const losses[] = { "none", "other", "dropped",
                                          "stolen", "destroyed" };

    *o = cg.zeroobj;
    if (otyp < 0)
        otyp = STRANGE_OBJECT;
    like = otyp < NUM_OBJECTS ? otyp : ext_like_otyp(otyp);
    o->o_id = (unsigned) id_number(json_member(r, "id"));
    o->otyp = otyp;
    o->oclass = objects[otyp].oc_class;
    o->where = OBJ_FREE;
    /* as mksobj leaves it: NON_PM, but 0 where the field is a flag */
    o->corpsenm = (otyp == LOADSTONE || otyp == BOULDER) ? 0 : NON_PM;
    o->quan = get_long(r, "quantity");
    o->owt = get_int(r, "weight");
    let = get_str(r, "inventoryLetter");
    o->invlet = let ? *let : 0;
    o->oartifact = artifact_of(get_str(r, "artifact"));
    o->age = get_long(r, "age");
    o->owornmask = get_long(r, "wornMask");
    o->oeaten = get_int(r, "nutritionRemaining");
    o->timed = get_int(r, "timersAttached");
    o->oeroded = get_int(c, "primaryDamage");
    o->oeroded2 = get_int(c, "secondaryDamage");
    o->oerodeproof = get_bool(c, "damageProof");
    o->recharged = get_int(c, "rechargeCount");
    if (get_bool(c, "onIce") && !o->recharged)
        o->recharged = 1;
    o->olocked = get_bool(c, "locked") || get_bool(um, "olocked");
    o->obroken = get_bool(c, "broken") || get_bool(um, "obroken");
    o->otrapped = get_bool(c, "hazardActive") || get_bool(um, "otrapped");
    o->blessed = get_bool(r, "blessed");
    o->cursed = get_bool(r, "cursed");
    o->known = get_bool(r, "knownExact");
    o->dknown = get_bool(r, "knownDescription");
    o->bknown = get_bool(r, "knownBuc");
    o->rknown = get_bool(r, "knownErosionProof");
    o->cknown = get_bool(r, "knownContents");
    o->lknown = get_bool(r, "knownLock");
    o->tknown = get_bool(r, "knownTrap");
    o->unpaid = get_bool(r, "unpaid");
    o->no_charge = get_bool(r, "noCharge");
    o->lamplit = get_bool(r, "lit");
    o->greased = get_bool(r, "greased");
    o->globby = get_bool(r, "globby");
    o->pickup_prev = get_bool(r, "pickedUpPreviously");
    o->ghostly = get_bool(r, "ghostly");
    o->how_lost = (s = get_str(r, "lossReason")) ? key_index_in(losses, SIZE(losses), s) : 0;
    if (o->how_lost > 4)
        o->how_lost = 0;
    o->bypass = get_bool(um, "bypass");
    if (!get_int(r, "studyCount"))
        o->usecount = get_int(um, "usecount");

    /* the type-selected fields (livesnap.c put_object_state) */
    kind = LSK_OBJDEF[like].state;
    switch (kind) {
    case LSK_SK_ENCHANTMENT:
        spe = get_int(r, "enchantment");
        break;
    case LSK_SK_CHARGES:
        spe = get_int(r, "charges");
        break;
    case LSK_SK_CORPSE:
    case LSK_SK_FIGURINE:
    case LSK_SK_STATUE:
        o->corpsenm = mndx_of(get_str(r, "species"));
        s = get_str(r, "gender");
        spe = !s ? 0 : !strcmp(s, "male") ? CORPSTAT_MALE
              : !strcmp(s, "female") ? CORPSTAT_FEMALE
              : !strcmp(s, "neuter") ? CORPSTAT_NEUTER : 0;
        if (kind == LSK_SK_STATUE && get_bool(r, "historic"))
            spe |= CORPSTAT_HISTORIC;
        break;
    case LSK_SK_EGG:
        o->corpsenm = mndx_of(get_str(r, "species"));
        spe = get_bool(r, "laidByHero") ? 1 : get_bool(r, "royalJellyUpgraded") ? 2 : 0;
        break;
    case LSK_SK_TIN:
        o->corpsenm = mndx_of(get_str(r, "species"));
        s = get_str(r, "tinContents");
        if (s && !strcmp(s, "spinach")) {
            spe = 1;
        } else {
            int prep = key_index(LSK_TIN_PREP, get_str(r, "preparation"));

            spe = prep >= 0 ? -(prep + 1) : 0;
        }
        break;
    case LSK_SK_FRUIT:
        spe = (int) id_number(json_member(r, "fruit"));
        break;
    case LSK_SK_CANDY_WRAPPER:
        spe = key_index(LSK_CANDY, get_str(r, "wrapper"));
        if (spe < 0)
            spe = 0;
        break;
    case LSK_SK_TOWEL:
        spe = get_int(r, "wetness");
        break;
    case LSK_SK_CANDELABRUM:
        spe = get_int(r, "attachedCandles");
        break;
    case LSK_SK_MAGIC_LAMP:
        spe = get_bool(r, "djinniPresent");
        break;
    case LSK_SK_SPECIAL_CONTAINER:
        s = get_str(r, "specialContents");
        spe = !s ? 0 : !strcmp(s, "Schrodinger's cat") ? 1
              : !strcmp(s, "royal coffers") ? 2 : 0;
        break;
    case LSK_SK_LEASH:
        o->leashmon = (unsigned) id_number(json_member(r, "leashedMonster"));
        break;
    case LSK_SK_POTION_ORIGIN:
        o->fromsink = get_bool(r, "fromSink");
        break;
    case LSK_SK_SPELLBOOK_STUDY:
    case LSK_SK_NOVEL:
        if (kind == LSK_SK_NOVEL)
            o->novelidx = get_int(r, "novelIndex");
        o->spestudied = get_int(r, "studyCount");
        break;
    case LSK_SK_SCARE_MONSTER_SCROLL:
        s = get_str(r, "pickupState");
        spe = s && !strcmp(s, "picked up");
        break;
    case LSK_SK_MAIL_SCROLL:
        s = get_str(r, "provenance");
        spe = !s ? 0 : !strcmp(s, "bones or wish") ? 1
              : !strcmp(s, "written") ? 2 : 0;
        break;
    case LSK_SK_VENOM:
        spe = get_bool(r, "createdByHero");
        break;
    case LSK_SK_LIGHT_ORIGIN:
        spe = !get_bool(r, "transformedFromSpecialLight");
        break;
    case LSK_SK_STACK_VARIANT:
        spe = get_int(r, "stackVariant");
        break;
    default:
        break;
    }
    if (json_member(um, "spe")->t == 'n') /* outside the typed field's range */
        spe = get_int(um, "spe");
    o->spe = spe;
    if (json_member(um, "corpsenm")->t == 'n')
        o->corpsenm = get_int(um, "corpsenm");
    carrier = json_member(json_member(json_member(r, "extensions"), "org.nethack.saddle-carrier-history"),
                "formerCarrier");
    if (otyp == SADDLE && carrier->t == 's')
        o->corpsenm = (int) id_number(carrier); /* the m_id of its last steed */

    /* the attached extras */
    if ((s = get_str(x, "givenName")) != 0)
        new_oname(o, (int) strlen(s) + 1), Strcpy(ONAME(o), s);
    if (json_member(x, "associatedIdentity")->t == 's') {
        newomid(o);
        OMID(o) = (unsigned) id_number(json_member(x, "associatedIdentity"));
    } else if (json_member(x, "billingWeight")->t == 'n') {
        newomid(o);
        OMID(o) = (unsigned) get_int(x, "billingWeight");
    }
    remember(&objmap, &nobjs, &capobjs, o->o_id, o);
    return o;
}

static struct monst *read_monster(struct jv *, boolean nested);

/* what read_object leaves for later: an attached monster (a corpse's or
   statue's), read once the monster types are known */
static void
read_object_monster(struct obj *o, struct jv *r)
{
    struct jv *m = json_member(json_member(r, "extra"), "attachedMonster");

    if (m->t == 'o') {
        struct monst *mm = read_monster(m, TRUE);

        newomonst(o);
        *OMONST(o) = *mm;
        free(mm);
    }
}

/* ---- 6: monsters ------------------------------------------------------------ */

static int
speed_of(const char *s)
{
    return !s ? 0 : !strcmp(s, "slowed") ? MSLOW : !strcmp(s, "fast") ? MFAST
                                                                        : 0;
}

/* MonsterAppearance back to m_ap_type / mappearance / corpse species */
static void
read_appearance(struct jv *a, uchar *ap_type, unsigned *appearance,
                int *corpsenm)
{
    const char *kind = get_str(a, "kind"), *v = get_str(a, "value");

    *corpsenm = NON_PM;
    if (!kind || !strcmp(kind, "self")) {
        *ap_type = M_AP_NOTHING, *appearance = 0;
    } else if (!strcmp(kind, "map feature")) {
        *ap_type = M_AP_FURNITURE;
        *appearance = (unsigned) key_index(LSK_MAPSYM, v);
        if (*appearance == S_altar)
            *corpsenm = Align2amask(align_of(get_str(a, "altarAlignment")));
    } else if (!strcmp(kind, "object")) {
        *ap_type = M_AP_OBJECT;
        *appearance = (unsigned) otyp_of(v);
        if (json_member(a, "objectSpecies")->t == 's')
            *corpsenm = mndx_of(get_str(a, "objectSpecies"));
        else if (json_member(a, "fruit")->t == 's')
            *corpsenm = (int) id_number(json_member(a, "fruit"));
    } else if (!strcmp(kind, "monster")) {
        *ap_type = M_AP_MONSTER, *appearance = (unsigned) mndx_of(v);
    }
}

static int
room_slot(struct jv *v)
{
    return (int) id_number(v);
}

static void
read_monster_extra(struct monst *m, struct jv *x)
{
    struct jv *e;
    const char *s;
    int i;

    if ((s = get_str(x, "givenName")) != 0)
        new_mgivenname(m, (int) strlen(s) + 1), Strcpy(MGIVENNAME(m), s);
    if ((e = json_member(x, "pet"))->t == 'o') {
        struct edog *d;

        newedog(m);
        d = EDOG(m);
        d->droptime = get_long(e, "lastDropMove");
        d->dropdist = get_int(e, "lastDropDistance");
        d->apport = get_int(e, "apport");
        d->whistletime = get_long(e, "lastWhistleMove");
        d->hungrytime = get_long(e, "hungryAtMove");
        d->ogoal.x = get_x(e, "previousGoal"), d->ogoal.y = get_y(e, "previousGoal");
        d->abuse = get_int(e, "abuse");
        d->revivals = get_int(e, "revivals");
        d->mhpmax_penalty = get_int(e, "maximumHpPenalty");
        d->killed_by_u = get_bool(e, "heroTriedToKill");
    }
    if ((e = json_member(x, "minion"))->t == 'o') {
        newemin(m);
        EMIN(m)->min_align = align_of(get_str(e, "alignment"));
        EMIN(m)->renegade = get_bool(e, "renegade");
    }
    if ((e = json_member(x, "priest"))->t == 'o') {
        struct epri *p;

        newepri(m);
        p = EPRI(m);
        p->shralign = align_of(get_str(e, "shrineAlignment"));
        p->shroom = (schar) (room_slot(json_member(e, "shrineRoom")) + ROOMOFFSET);
        p->shrpos.x = get_x(e, "shrinePosition");
        p->shrpos.y = get_y(e, "shrinePosition");
        level_of(json_member(e, "shrineLevel"), &p->shrlevel);
        p->cheapskate_count = get_int(e, "cheapskateCount");
        p->intone_time = get_long(e, "lastIntoneMove");
        p->enter_time = get_long(e, "lastEnterMove");
        p->hostile_time = get_long(e, "lastHostileMove");
        p->peaceful_time = get_long(e, "lastPeacefulMove");
    }
    if ((e = json_member(x, "shopkeeper"))->t == 'o') {
        struct eshk *k;
        struct jv *bill = json_member(e, "bill");

        neweshk(m);
        k = ESHK(m);
        k->robbed = get_long(e, "robbed");
        k->credit = get_long(e, "credit");
        k->debit = get_long(e, "debit");
        k->loan = get_long(e, "loan");
        k->shoptype = key_index(LSK_ROOMTYPE, get_str(e, "shopType"));
        k->shoproom = (schar) (room_slot(json_member(e, "shopRoom")) + ROOMOFFSET);
        k->following = get_bool(e, "following");
        k->surcharge = get_bool(e, "surcharge");
        k->dismiss_kops = get_bool(e, "dismissKops");
        k->shk.x = get_x(e, "homePosition"), k->shk.y = get_y(e, "homePosition");
        k->shd.x = get_x(e, "doorPosition"), k->shd.y = get_y(e, "doorPosition");
        level_of(json_member(e, "shopLevel"), &k->shoplevel);
        k->billct = 0;
        for (i = 0; i < jlen(bill) && i < BILLSZ; i++) {
            struct jv *b = json_element(bill, i);

            k->bill[i].bo_id = (unsigned) id_number(json_member(b, "objectId"));
            k->bill[i].useup = get_bool(b, "usedUp");
            k->bill[i].price = get_long(b, "unitPrice");
            k->bill[i].bquan = get_long(b, "usedQuantity");
            k->billct++;
        }
        k->bill_p = get_bool(e, "occupancyRecheckPending")
                        ? (struct bill_x *) -1000 : &k->bill[0];
        k->break_seq = get_long(e, "breakSequence");
        k->seq_peaceful = get_bool(e, "sequenceWasPeaceful");
        k->visitct = get_int(e, "visitCount");
        Strcpy(k->customer, (s = get_str(e, "customerName")) ? s : "");
        Strcpy(k->shknam, (s = get_str(e, "shopkeeperName")) ? s : "");
    }
    if ((e = json_member(x, "vaultGuard"))->t == 'o') {
        struct egd *g;
        struct jv *fc = json_member(e, "fakeCorridor");

        newegd(m);
        g = EGD(m);
        g->fcbeg = get_int(e, "restoreCursor");
        g->fcend = get_int(e, "constructedLength");
        g->vroom = room_slot(json_member(e, "vaultRoom"));
        g->gdx = get_x(e, "goal"), g->gdy = get_y(e, "goal");
        g->ogx = get_x(e, "previousPosition"), g->ogy = get_y(e, "previousPosition");
        level_of(json_member(e, "homeLevel"), &g->gdlevel);
        g->warncnt = get_int(e, "warningCount");
        g->dropgoldcnt = get_int(e, "dropGoldDemandCount");
        g->gddone = get_bool(e, "released");
        g->witness = get_int(e, "witnessFlags");
        for (i = 0; i < jlen(fc) && i < FCSIZ; i++) {
            struct jv *f = json_element(fc, i);
            int fl;

            g->fakecorr[i].fx = get_x(f, "position");
            g->fakecorr[i].fy = get_y(f, "position");
            read_terrain_flag_state(json_member(f, "state"), &g->fakecorr[i].ftyp, &fl);
            g->fakecorr[i].flags = fl;
        }
    }
    if ((e = json_member(x, "bones"))->t == 'o') {
        struct ebones *b;

        newebones(m);
        b = EBONES(m);
        b->role = key_index(LSK_ROLE, get_str(e, "role"));
        b->race = key_index(LSK_RACE, get_str(e, "race"));
        b->oldalign.type = align_of(get_str(json_member(e, "oldAlignment"), "type"));
        b->oldalign.record = get_int(json_member(e, "oldAlignment"), "record");
        b->oldalign.abuse = get_int(json_member(e, "oldAlignment"), "abuse");
        b->deathlevel = get_int(e, "experienceLevelAtDeath");
        b->luck = get_int(e, "luck");
        b->mnum = mndx_of(get_str(e, "species"));
        b->female = get_bool(e, "female");
        b->demigod = get_bool(e, "demigod");
        b->crowned = get_bool(e, "crowned");
    }
}

/* A monster from its record, not yet anywhere (its inventory, weapon and
   place come later); a nested one (a corpse's) is kept out of the map. */
static struct monst *
read_monster(struct jv *r, boolean nested)
{
    struct monst *m = newmonst();
    struct jv *st = json_member(r, "statuses"), *ts = json_member(r, "transitState"),
              *trk = json_member(r, "track"), *w = json_member(r, "wormState");
    const char *pl = get_str(r, "placement"), *s;
    int mndx = mndx_of(get_str(r, "species")), i, corpsenm;
    uchar ap_type;
    unsigned appearance;

    *m = cg.zeromonst;
    if (mndx < LOW_PM)
        mndx = PM_GIANT_ANT;
    m->m_id = (unsigned) id_number(json_member(r, "id"));
    m->data = &mons[mndx];
    m->mnum = mndx;
    m->cham = (json_member(r, "originalShapechangerSpecies")->t == 's')
                  ? mndx_of(get_str(r, "originalShapechangerSpecies")) : NON_PM;
    if (!pl || !strcmp(pl, "floor") || !strcmp(pl, "deleted"))
        m->mstate = 0;
    else if (!strcmp(pl, "detached"))
        m->mstate = MON_DETACH;
    else if (!strcmp(pl, "limbo"))
        m->mstate = MON_LIMBO | MON_MIGRATING;
    else if (!strcmp(pl, "migrating"))
        m->mstate = MON_MIGRATING;
    else if (!strcmp(pl, "following"))
        m->mstate = MON_ENDGAME_FREE;
    if (get_bool(ts, "bubbleMoving")) m->mstate |= MON_BUBBLEMOVE;
    if (get_bool(ts, "endgameFree")) m->mstate |= MON_ENDGAME_FREE;
    if (get_bool(ts, "endgameMigrating")) m->mstate |= MON_ENDGAME_MIGR;
    if (get_bool(ts, "obliterate")) m->mstate |= MON_OBLITERATE;
    if (get_bool(ts, "stillArriving")) m->mstate |= MON_STILL_ARRIVING;
    m->mstate |= get_long(json_member(r, "unmodeledState"), "mstate");
    if (json_member(r, "position")->t == 'a')
        m->mx = get_x(r, "position"), m->my = get_y(r, "position");
    m->mux = get_x(r, "believedHeroPosition");
    m->muy = get_y(r, "believedHeroPosition");
    for (i = 0; i < MTSZ && i < jlen(trk); i++) {
        m->mtrack[i].x = (coordxy) jnum(json_element(json_element(trk, i), 0));
        m->mtrack[i].y = (coordxy) jnum(json_element(json_element(trk, i), 1));
    }
    m->mgoal.x = get_x(r, "goal"), m->mgoal.y = get_y(r, "goal");
    m->mhp = get_int(r, "hitPoints");
    m->mhpmax = get_int(r, "maximumHitPoints");
    m->m_lev = get_int(r, "level");
    m->malign = get_int(r, "alignmentValue");
    m->movement = get_int(r, "movement");
    m->mspeed = speed_of(get_str(r, "speed"));
    m->permspeed = speed_of(get_str(r, "intrinsicSpeed"));
    m->mlstmv = get_long(r, "lastMove");
    m->mspec_used = get_int(r, "specialCooldown");
    m->meating = get_int(r, "eatingTurns");
    m->mtame = get_int(r, "tameness");
    m->mfleetim = get_int(r, "fleeTurns");
    m->mblinded = get_int(r, "blindTurns");
    m->mfrozen = get_int(r, "frozenTurns");
    m->mstrategy = (unsigned long) jnum(json_member(r, "strategy"));
    m->mtrapseen = get_long(r, "trapKnowledge");
    if (m->mstate & MON_MIGRATING) {
        d_level to;
        struct jv *a = json_member(r, "originLevel");

        level_of(json_member(r, "destinationLevel"), &to);
        m->mux = to.dnum, m->muy = to.dlevel;
        m->mtrack[0].x = key_index(LSK_MIGR_ARRIVAL, get_str(r, "arrivalMode"));
        m->mtrack[0].y = (get_bool(r, "arrivingFromDeeperLevel") ? 1 : 0)
                         | (get_bool(r, "originWasWizardTower") ? 2 : 0);
        m->mtrack[1].x = get_x(r, "preferredPosition");
        m->mtrack[1].y = get_y(r, "preferredPosition");
        m->mtrack[2].x = ledger_to_dnum((xint16) get_int(a, "ledger"));
        m->mtrack[2].y = ledger_to_dlev((xint16) get_int(a, "ledger"));
    }
    if (get_bool(r, "speciesLeftovers"))
        m->migflags |= MIGR_LEFTOVERS;
    m->mintrinsics = (unsigned short) get_long(r, "intrinsicResistances");
    m->mextrinsics = (unsigned short) get_long(r, "extrinsicResistances");
    m->seen_resistance = (unsigned long) jnum(json_member(r, "observedHeroResistances"));
    m->female = get_bool(st, "female");
    m->minvis = get_bool(st, "invisible");
    m->invis_blkd = get_bool(st, "invisibilityBlocked");
    m->perminvis = get_bool(st, "intrinsicallyInvisible");
    m->mcan = get_bool(st, "cancelled");
    m->mburied = get_bool(st, "buried");
    m->mundetected = get_bool(st, "undetected");
    m->mcansee = get_bool(st, "canSee");
    m->mrevived = get_bool(st, "revived");
    m->mcloned = get_bool(st, "cloned");
    m->mavenge = get_bool(st, "vengeful");
    m->mflee = get_bool(st, "fleeing");
    m->msleeping = get_bool(st, "sleeping");
    m->mstun = get_bool(st, "stunned");
    m->mcanmove = get_bool(st, "canMove");
    m->mconf = get_bool(st, "confused");
    m->mpeaceful = get_bool(st, "peaceful");
    m->mtrapped = get_bool(st, "trapped");
    m->mleashed = get_bool(st, "leashed");
    m->isshk = get_bool(st, "shopkeeper");
    m->isminion = get_bool(st, "minion");
    m->isgd = get_bool(st, "vaultGuard");
    m->ispriest = get_bool(st, "priest");
    m->iswiz = get_bool(st, "wizard");
    m->mtemplit = get_bool(st, "temporarilyLit");
    m->meverseen = get_bool(st, "everSeen");
    m->mspotted = get_bool(st, "currentlySpotted");
    m->mwandexp = get_bool(st, "wandExperienced");
    m->mgenmklev = get_bool(st, "generatedWithLevel");
    read_appearance(json_member(r, "appearance"), &ap_type, &appearance, &corpsenm);
    m->m_ap_type = ap_type, m->mappearance = appearance;
    if (get_bool(json_member(r, "appearance"), "descriptionKnown"))
        m->m_ap_type |= M_AP_F_DKNOWN;
    if (corpsenm != NON_PM) {
        newmcorpsenm(m);
        MCORPSENM(m) = corpsenm;
    }
    m->misc_worn_check = get_long(r, "wornMask");
    if (get_bool(r, "gearRecheckPending"))
        m->misc_worn_check |= I_SPECIAL;
    m->weapon_check = key_index(LSK_WEAPONCHECK, get_str(r, "weaponPreference"));
    if ((s = get_str(w, "kind")) && !strcmp(s, "level worm"))
        m->wormno = (int) id_number(json_member(w, "wormId"));
    else if (s && !strcmp(s, "detached segments"))
        m->wormno = get_int(w, "segmentCount");
    read_monster_extra(m, json_member(r, "extra"));
    if (!nested)
        remember(&monmap, &nmons, &capmons, m->m_id, m);
    return m;
}

/* ---- RememberedGlyph (sections 5.1, 8.2) --------------------------------- */

static int
read_remembered_glyph(struct jv *g)
{
    const char *k = get_str(g, "kind"), *s;

    if (!k || !strcmp(k, "unexplored"))
        return GLYPH_UNEXPLORED;
    if (!strcmp(k, "nothing"))
        return GLYPH_NOTHING;
    if (!strcmp(k, "invisible monster"))
        return GLYPH_INVISIBLE;
    if (!strcmp(k, "warning"))
        return warning_to_glyph(get_int(g, "level"));
    if (!strcmp(k, "trap"))
        return cmap_to_glyph(trap_to_defsym(key_index(LSK_TRAP, get_str(g, "trap"))));
    if (!strcmp(k, "terrain")) {
        static const char *const sets[] = { "main", "Mines", "Gehennom",
                                            "Fort Ludios", "Sokoban" };
        static const char *const altars[] = { "unaligned", "chaotic",
                                              "neutral", "lawful" };
        int cmap = key_index(LSK_MAPSYM, get_str(g, "symbol")), set, a;

        if (cmap == S_altar) {
            a = key_index_in(altars, SIZE(altars), get_str(g, "altarAlignment"));
            return GLYPH_ALTAR_OFF + (a < 0 ? 4 : a);
        }
        if (cmap >= S_vwall && cmap <= S_trwall) {
            set = key_index_in(sets, SIZE(sets), get_str(g, "wallSet"));
            return GLYPH_CMAP_MAIN_OFF + (set < 0 ? 0 : set)
                       * (S_trwall - S_vwall + 1) + cmap - S_vwall;
        }
        return cmap < 0 ? GLYPH_UNEXPLORED : cmap_to_glyph(cmap);
    }
    if (!strcmp(k, "monster")) {
        int mndx = mndx_of(get_str(g, "species"));
        boolean fem = (s = get_str(g, "gender")) && !strcmp(s, "female");

        s = get_str(g, "presentation");
        if (mndx < LOW_PM)
            mndx = PM_GIANT_ANT;
        return mndx + (!s || !strcmp(s, "normal")
                       ? (fem ? GLYPH_MON_FEM_OFF : GLYPH_MON_MALE_OFF)
                       : !strcmp(s, "pet")
                         ? (fem ? GLYPH_PET_FEM_OFF : GLYPH_PET_MALE_OFF)
                       : !strcmp(s, "ridden")
                         ? (fem ? GLYPH_RIDDEN_FEM_OFF : GLYPH_RIDDEN_MALE_OFF)
                         : (fem ? GLYPH_DETECT_FEM_OFF : GLYPH_DETECT_MALE_OFF));
    }
    if (!strcmp(k, "object")) {
        struct jv *d = json_member(g, "detail");
        boolean top = get_bool(g, "pileTop");
        const char *dk = get_str(d, "kind");
        int mndx = mndx_of(get_str(d, "species")), otyp;

        if (dk && !strcmp(dk, "corpse"))
            return mndx + (top ? GLYPH_BODY_PILETOP_OFF : GLYPH_BODY_OFF);
        if (dk && !strcmp(dk, "statue")) {
            boolean fem = (s = get_str(d, "gender")) && !strcmp(s, "female");

            return mndx + (fem ? (top ? GLYPH_STATUE_FEM_PILETOP_OFF
                                      : GLYPH_STATUE_FEM_OFF)
                               : (top ? GLYPH_STATUE_MALE_PILETOP_OFF
                                      : GLYPH_STATUE_MALE_OFF));
        }
        if (dk && !strcmp(dk, "object class"))
            otyp = key_index(LSK_OBJCLASS, get_str(d, "objectClass")); /* generic [n] */
        else
            otyp = otyp_of(get_str(d, dk && !strcmp(dk, "appearance")
                                     ? "appearance" : "object"));
        if (otyp < 0)
            otyp = STRANGE_OBJECT;
        return otyp + (top ? GLYPH_OBJ_PILETOP_OFF : GLYPH_OBJ_OFF);
    }
    return GLYPH_UNEXPLORED;
}

/* ---- the presentation part: the screen the exporter showed ---------------- */

/* the record's map memory, kept through the redraw: newsym() refreshes the
   memory of every square in view, even one the hero had not looked at again
   since it changed (a pet placed after the screen was drawn) */
static int kept_memory[COLNO][ROWNO];

static void
keep_memory(boolean restore)
{
    coordxy x, y;

    for (x = 1; x < COLNO; x++)
        for (y = 0; y < ROWNO; y++)
            if (restore)
                levl[x][y].glyph = kept_memory[x][y];
            else
                kept_memory[x][y] = levl[x][y].glyph;
}

static int
read_drawn_glyph(struct jv *g)
{
    const char *k = get_str(g, "kind");

    if (!k || strcmp(k, "swallow"))
        return read_remembered_glyph(g);
    return GLYPH_SWALLOW_OFF + (mndx_of(get_str(g, "species")) << 3)
           + key_index(LSK_MAPSYM, get_str(g, "symbol")) - S_sw_tl;
}

/* Every square shows its drawnGlyphs entry, or else its remembered glyph;
   without a list (null) the redraw stands. */
static void
read_drawn_glyphs(struct jv *drawn)
{
    coordxy x, y;
    int i;

    if (drawn->t != 'a')
        return;
    for (x = 1; x < COLNO; x++)
        for (y = 0; y < ROWNO; y++)
            show_glyph(x, y, levl[x][y].glyph);
    for (i = 0; i < jlen(drawn); i++) {
        struct jv *e = json_element(drawn, i);

        show_glyph(get_int(e, "x"), get_int(e, "y"), read_drawn_glyph(json_member(e, "glyph")));
    }
}

/* The turn the status line shows, when a run's last step left it behind:
   timebot() with moves equal to it. */
static void
read_status_time(struct jv *shown)
{
    long now = svm.moves;

    if (shown->t != 'n' && shown->t != 's')
        return;
    svm.moves = jnum(shown);
    gu.update_all = TRUE;
    timebot();
    gu.update_all = FALSE;
    svm.moves = now;
}

/* ---- 5: the hero ------------------------------------------------------------ */

static const char *const attr_names[] = { "strength", "intelligence",
                                          "wisdom", "dexterity",
                                          "constitution", "charisma" };

static void
read_attribute_set(struct jv *v, struct attribs *a)
{
    int i;

    for (i = 0; i < A_MAX; i++)
        a->a[i] = get_int(v, attr_names[i]);
}

/* a list of room IDs as one of u's room strings */
static void
read_room_list(struct jv *v, char *rooms, int size)
{
    int i;

    for (i = 0; i < jlen(v) && i < size - 1; i++)
        rooms[i] = (char) (id_number(json_element(v, i)) + ROOMOFFSET);
    rooms[i] = 0;
}

static int
hunger_of(const char *s)
{
    static const char *const names[] = { "satiated", "not hungry", "hungry",
                                         "weak", "fainting", "fainted",
                                         "starved" };
    int i = s ? key_index_in(names, SIZE(names), s) : -1;

    return i < 0 ? NOT_HUNGRY : i;
}

/* the hero's own state; the objects and monsters it names are linked by
   link_hero() once they exist */
static void
read_hero(struct jv *h)
{
    struct jv *v, *e, *a;
    const char *s;
    int i, mndx;
    unsigned appearance;
    uchar ap_type;
    static const char *const trap_kinds[] = { "none", "bear trap", "pit",
                                              "web", "lava",
                                              "embedded in floor",
                                              "buried ball" }; /* TT_* */

    u.ux = get_x(h, "position"), u.uy = get_y(h, "position");
    u.ux0 = get_x(h, "previousPosition"), u.uy0 = get_y(h, "previousPosition");
    v = json_member(h, "direction");
    u.dx = get_int(v, "dx"), u.dy = get_int(v, "dy"), u.dz = get_int(v, "dz");
    if (json_member(h, "travelTarget")->t == 'a')
        u.tx = get_x(h, "travelTarget"), u.ty = get_y(h, "travelTarget");
    level_of(json_member(h, "level"), &u.uz);
    level_of(json_member(h, "previousLevel"), &u.uz0);
    level_of(json_member(h, "destinationLevel"), &u.utolev);
    v = json_member(h, "destinationType");
    s = get_str(v, "mechanism");
    u.utotype = UTOTYPE_NONE;
    if (u.utolev.dlevel) {
        if (s && !strcmp(s, "portal")) u.utotype |= UTOTYPE_PORTAL;
        else if (s && !strcmp(s, "falling")) u.utotype |= UTOTYPE_FALLING;
        else if (s && !strcmp(s, "stairs")) u.utotype |= UTOTYPE_ATSTAIRS;
        if (get_bool(v, "removePortal")) u.utotype |= UTOTYPE_RMPORTAL;
        if (get_bool(v, "deferred")) u.utotype |= UTOTYPE_DEFERRED;
    }
    level_of(json_member(h, "cameFromLevel"), &u.ucamefrom);
    u.umoved = get_bool(h, "moved");
    u.last_str_turn = get_int(h, "corridorTurnBias");
    u.umovement = get_int(h, "movementPoints");

    v = json_member(h, "experience");
    u.ulevel = get_int(v, "currentLevel");
    u.ulevelmax = get_int(v, "highestRecoverableLevel");
    u.ulevelpeak = get_int(v, "highestLevelEver");
    u.uexp = get_long(v, "experiencePoints");
    u.urexp = get_long(v, "scoreExperience");
    for (i = 0; i < MAXULEV; i++) {
        u.uhpinc[i] = (xint16) jnum(json_element(json_member(v, "levelHpGains"), i));
        u.ueninc[i] = (xint16) jnum(json_element(json_member(v, "levelEnergyGains"), i));
    }
    v = json_member(h, "health");
    u.uhp = get_int(v, "current"), u.uhpmax = get_int(v, "maximum");
    u.uhppeak = get_int(v, "peakMaximum");
    v = json_member(h, "energy");
    u.uen = get_int(v, "current"), u.uenmax = get_int(v, "maximum");
    u.uenpeak = get_int(v, "peakMaximum");

    v = json_member(h, "polymorph");
    u.umonster = mndx_of(get_str(v, "baseSpecies"));
    u.umonnum = mndx_of(get_str(v, "currentSpecies"));
    u.mcham = (json_member(v, "chameleonBaseSpecies")->t == 's')
                  ? mndx_of(get_str(v, "chameleonBaseSpecies")) : NON_PM;
    u.mh = get_int(v, "currentHp"), u.mhmax = get_int(v, "maximumHp");
    u.mtimedone = get_int(v, "remainingTurns");
    read_attribute_set(json_member(v, "savedHumanCurrentAttributes"), &u.macurr);
    read_attribute_set(json_member(v, "savedHumanMaximumAttributes"), &u.mamax);
    u.mfemale = (s = get_str(v, "savedHumanGender")) && !strcmp(s, "female");
    read_appearance(json_member(v, "appearance"), &ap_type, &appearance, &mndx);
    gy.youmonst.m_ap_type = ap_type, gy.youmonst.mappearance = appearance;

    v = json_member(h, "attributes");
    for (i = 0; i < A_MAX; i++) {
        a = json_member(v, attr_names[i]);
        u.acurr.a[i] = get_int(a, "current");
        u.amax.a[i] = get_int(a, "maximum");
        u.abon.a[i] = get_int(a, "bonus");
        u.aexe.a[i] = get_int(a, "exercise");
        u.atemp.a[i] = get_int(a, "temporary");
        u.atime.a[i] = get_int(a, "temporaryTimeout");
    }
    v = json_member(h, "properties");
    for (i = 1; i <= LAST_PROP; i++) {
        a = json_member(v, LSK_PROPERTY[i]);
        u.uprops[i].intrinsic = get_long(a, "intrinsic");
        u.uprops[i].extrinsic = get_long(a, "extrinsic");
        u.uprops[i].blocked = get_long(a, "blocked");
    }
    v = json_member(h, "visionRanges");
    u.nv_range = get_int(v, "night");
    u.xray_range = get_int(v, "xray");
    u.unblind_telepat_range = get_int(v, "unblindTelepathy");
    v = json_member(h, "hunger");
    u.uhunger = get_int(v, "nutrition");
    u.uhs = hunger_of(get_str(v, "category"));
    v = json_member(h, "alignment");
    u.ualign.type = align_of(get_str(v, "type"));
    u.ualign.record = get_int(v, "record");
    u.ualign.abuse = get_int(v, "abuse");
    u.ualignbase[A_ORIGINAL] = align_of(get_str(v, "baseOriginal"));
    u.ualignbase[A_CURRENT] = align_of(get_str(v, "baseCurrent"));
    v = json_member(h, "luck");
    u.uluck = get_int(v, "base"), u.moreluck = get_int(v, "carriedBonus");
    v = json_member(h, "combatBonuses");
    u.uhitinc = get_int(v, "toHit");
    u.udaminc = get_int(v, "damage");
    u.uac = get_int(v, "armorClass");
    u.uspellprot = get_int(v, "spellProtection");
    u.usptime = get_int(v, "spellProtectionRemaining");
    u.uspmtime = get_int(v, "spellProtectionInterval");
    v = json_member(h, "prayer");
    u.ugangr = get_int(v, "godAnger");
    u.ugifts = get_int(v, "artifactGifts");
    u.ublessed = get_int(v, "blessing");
    u.ublesscnt = get_int(v, "blessingCooldown");
    u.uinvulnerable = get_bool(v, "invulnerable");
    u.udg_cnt = get_int(v, "demigodTurns");
    v = json_member(h, "rooms");
    read_room_list(json_member(v, "currentRooms"), u.urooms, SIZE(u.urooms));
    read_room_list(json_member(v, "previousRooms"), u.urooms0, SIZE(u.urooms0));
    read_room_list(json_member(v, "enteredRooms"), u.uentered, SIZE(u.uentered));
    read_room_list(json_member(v, "currentShops"), u.ushops, SIZE(u.ushops));
    read_room_list(json_member(v, "previousShops"), u.ushops0, SIZE(u.ushops0));
    read_room_list(json_member(v, "enteredShops"), u.ushops_entered,
                   SIZE(u.ushops_entered));
    read_room_list(json_member(v, "leftShops"), u.ushops_left, SIZE(u.ushops_left));
    v = json_member(h, "trap");
    u.utrap = get_int(v, "remainingTurns");
    i = key_index_in(trap_kinds, SIZE(trap_kinds), get_str(v, "kind"));
    u.utraptype = i < 0 ? 0 : i;
    v = json_member(h, "swallowing");
    u.uswallow = get_bool(v, "active");
    u.uswldtim = get_int(v, "swallowedTurns");
    v = json_member(h, "riding");
    u.ugallop = get_int(v, "gallopTurns");
    u.urideturns = get_long(v, "totalRidingTurns");
    v = json_member(h, "punishment");
    u.bc_felt = get_int(v, "feltMask");
    /* listed bottom-up: the chain last is BCPOS_CHAIN (chain on top) */
    u.bc_order = jlen(json_member(v, "displayOrder")) == 2
                     ? ((s = jstr(json_element(json_member(v, "displayOrder"), 1)))
                        && !strcmp(s, "chain") ? 1 : 2)
                     : 0;
    u.bglyph = read_remembered_glyph(json_member(v, "ballUnderlyingGlyph"));
    u.cglyph = read_remembered_glyph(json_member(v, "chainUnderlyingGlyph"));
    if (u.bglyph == GLYPH_UNEXPLORED && !json_member(v, "ball")->t) /* never punished: */
        u.bglyph = 0;                    /* the zeroed start (livesnap.c) */
    if (u.cglyph == GLYPH_UNEXPLORED && !json_member(v, "chain")->t)
        u.cglyph = 0;
    gu.unweapon = get_bool(json_member(h, "equipment"), "showBashingReminder");

    v = json_member(h, "skills");
    u.weapon_slots = get_int(v, "slots");
    u.skills_advanced = get_int(v, "advances");
    for (i = 0; i < u.skills_advanced && i < P_SKILL_LIMIT; i++)
        u.skill_record[i] = key_index(LSK_SKILL,
                                  jstr(json_element(json_member(v, "advancementHistory"), i)));
    for (i = 0; i < P_NUM_SKILLS; i++) {
        a = json_member(json_member(v, "skills"), LSK_SKILL[i]);
        u.weapon_skills[i].skill = get_int(a, "current");
        u.weapon_skills[i].max_skill = get_int(a, "maximum");
        u.weapon_skills[i].advance = get_int(a, "advance");
    }
    u.twoweap = get_bool(v, "twoWeaponing");
    v = json_member(h, "spells");
    for (i = 0; i < MAXSPELL; i++) {
        a = json_element(v, i);
        svs.spl_book[i].sp_id = a->t ? otyp_of(get_str(a, "spell")) : NO_SPELL;
        svs.spl_book[i].sp_lev = get_int(a, "level");
        svs.spl_book[i].sp_know = get_int(a, "knowledge");
    }

    v = json_member(h, "conduct");
    u.uconduct.unvegetarian = get_long(v, "animalFood");
    u.uconduct.unvegan = get_long(v, "animalProduct");
    u.uconduct.food = get_long(v, "food");
    u.uconduct.gnostic = get_long(v, "gnostic");
    u.uconduct.weaphit = get_long(v, "weaponHits");
    u.uconduct.killer = get_long(v, "kills");
    u.uconduct.literate = get_long(v, "literate");
    u.uconduct.polypiles = get_long(v, "objectPolymorphs");
    u.uconduct.polyselfs = get_long(v, "selfPolymorphs");
    u.uconduct.wishes = get_long(v, "wishes");
    u.uconduct.wisharti = get_long(v, "artifactWishes");
    u.uconduct.hf_reserved1 = get_long(v, "historicElbereth");
    u.uconduct.sokocheat = get_long(v, "sokobanCheats");
    u.uconduct.pets = get_long(v, "petsObtained");
    u.uconduct.reserved1 = get_long(v, "reserved1");
    u.uconduct.reserved2 = get_long(v, "reserved2");
    u.uconduct.reserved3 = get_long(v, "reserved3");
    u.uconduct.reserved4 = get_long(v, "reserved4");
    v = json_member(h, "roleplay");
    u.uroleplay.blind = get_bool(v, "blind");
    u.uroleplay.nudist = get_bool(v, "nudist");
    u.uroleplay.deaf = get_bool(v, "deaf");
    u.uroleplay.pauper = get_bool(v, "pauper");
    u.uroleplay.reroll = get_bool(v, "rerollEnabled");
    u.uroleplay.numbones = get_long(v, "bonesFilesLoaded");
    u.uroleplay.numrerolls = get_long(v, "rerollsUsed");
    v = json_member(h, "events");
    u.uevent.minor_oracle = get_bool(v, "minorOracle");
    u.uevent.major_oracle = get_bool(v, "majorOracle");
    u.uevent.read_tribute = get_bool(v, "readTribute");
    u.uevent.qcalled = get_bool(v, "questCalled");
    u.uevent.qexpelled = get_bool(v, "questExpelled");
    u.uevent.qcompleted = get_bool(v, "questCompleted");
    u.uevent.uheard_tune = get_int(v, "castleTuneKnowledge");
    u.uevent.uopened_dbridge = get_bool(v, "openedCastleDrawbridge");
    u.uevent.invoked = get_bool(v, "invoked");
    u.uevent.gehennom_entered = get_bool(v, "enteredGehennom");
    u.uevent.uhand_of_elbereth = get_int(v, "handOfElbereth");
    u.uevent.udemigod = get_bool(v, "demigod");
    u.uevent.uvibrated = get_bool(v, "vibratingSquare");
    u.uevent.ascended = get_bool(v, "ascended");
    u.uevent.amulet_wish = get_bool(v, "amuletWish");
    v = json_member(h, "possessions");
    u.uhave.amulet = get_bool(v, "amulet");
    u.uhave.bell = get_bool(v, "bell");
    u.uhave.book = get_bool(v, "book");
    u.uhave.menorah = get_bool(v, "candelabrum");
    u.uhave.questart = get_bool(v, "questArtifact");
    v = json_member(h, "achievements");
    (void) memset(u.uachieved, 0, sizeof u.uachieved);
    for (i = 0; i < jlen(v) && i < SIZE(u.uachieved) - 1; i++) {
        a = json_element(v, i);
        u.uachieved[i] = key_index(LSK_ACHIEVEMENT, get_str(a, "achievement"));
        if ((s = get_str(a, "gender")) && !strcmp(s, "female"))
            u.uachieved[i] = -u.uachieved[i];
    }
    u.umortality = get_int(h, "mortality");
    u.ugrave_arise = (json_member(h, "graveAriseSpecies")->t == 's')
                         ? mndx_of(get_str(h, "graveAriseSpecies")) : NON_PM;
    u.umoney0 = get_long(h, "moneyAtStart");
    u.uinvault = get_int(h, "vaultTurns");
    u.usleep = get_long(h, "sleepStartMove");
    u.ulycn = (json_member(h, "lycanthropeSpecies")->t == 's')
                  ? mndx_of(get_str(h, "lycanthropeSpecies")) : NON_PM;
    u.usick_type = 0;
    for (i = 0; i < jlen(e = json_member(h, "sicknessKinds")); i++)
        u.usick_type |= !strcmp(jstr(json_element(e, i)), "food poisoning")
                            ? SICK_VOMITABLE : SICK_NONVOMITABLE;
    u.umconf = get_int(h, "confuseMonsterCharges");
    u.ucreamed = get_int(h, "creamBlindnessTurns");
    u.uinwater = get_bool(h, "inWater");
    u.uedibility = get_bool(h, "canSenseUnsafeFood");
    u.ucleansed = get_long(h, "lastCleansedMove");
    u.uburied = get_bool(h, "buried");
    u.uundetected = get_bool(h, "undetected");
    u.uhandedness = (s = get_str(h, "handedness")) && !strcmp(s, "left-handed");
}

/* the hero's references to objects and monsters */
static void
link_hero(struct jv *h)
{
    struct jv *e = json_member(h, "equipment"), *p = json_member(h, "punishment");
    static const struct {
        const char *key;
        struct obj **slot;
    } slots[] = {
        { "primaryWeapon", &uwep }, { "secondaryWeapon", &uswapwep },
        { "quiver", &uquiver }, { "armor", &uarm }, { "cloak", &uarmc },
        { "helmet", &uarmh }, { "shield", &uarms }, { "gloves", &uarmg },
        { "boots", &uarmf }, { "shirt", &uarmu }, { "amulet", &uamul },
        { "leftRing", &uleft }, { "rightRing", &uright },
        { "facewear", &ublindf },
    };
    int i;

    for (i = 0; i < SIZE(slots); i++)
        *slots[i].slot = OBJ_BY_ID(id_number(json_member(e, slots[i].key)));
    uskin = OBJ_BY_ID(id_number(json_member(e, "skin")));
    uball = OBJ_BY_ID(id_number(json_member(p, "ball")));
    uchain = OBJ_BY_ID(id_number(json_member(p, "chain")));
    u.ustuck = MON_BY_ID(id_number(json_member(json_member(h, "swallowing"), "stuckTo")));
    u.usteed = MON_BY_ID(id_number(json_member(json_member(h, "riding"), "steed")));
}

/* ---- 8, 9: a level document ---------------------------------------------- */

extern void livesnap_hero_track(int *count, int *next, coord **slots); /* track.c */
extern void livesnap_set_hero_track(int count, int next);               /* track.c */
extern int ext_op_set_description(int, int, const char *, int, int); /* ext.c */
extern const struct symparse loadsyms[];

static void
read_rect(struct jv *v, coordxy *lx, coordxy *ly, coordxy *hx, coordxy *hy)
{
    *lx = get_int(v, "lowX"), *hx = get_int(v, "highX");
    *ly = get_int(v, "lowY"), *hy = get_int(v, "highY");
}

static void
read_dest(struct jv *v, dest_area *d)
{
    read_rect(json_member(v, "area"), &d->lx, &d->ly, &d->hx, &d->hy);
    read_rect(json_member(v, "exclusionArea"), &d->nlx, &d->nly, &d->nhx, &d->nhy);
}

static void
read_level_flags(struct jv *v)
{
    struct levelflags *f = &svl.level.flags;

    f->nfountains = get_int(v, "fountainCount");
    f->nsinks = get_int(v, "sinkCount");
    f->has_shop = get_bool(v, "hasShop");
    f->has_vault = get_bool(v, "hasVault");
    f->has_zoo = get_bool(v, "hasZoo");
    f->has_court = get_bool(v, "hasCourt");
    f->has_morgue = get_bool(v, "hasMorgue");
    f->has_beehive = get_bool(v, "hasBeehive");
    f->has_barracks = get_bool(v, "hasBarracks");
    f->has_temple = get_bool(v, "hasTemple");
    f->has_swamp = get_bool(v, "hasSwamp");
    f->noteleport = get_bool(v, "noTeleport");
    f->hardfloor = get_bool(v, "hardFloor");
    f->nommap = get_bool(v, "noMagicMapping");
    f->hero_memory = get_bool(v, "heroMemory");
    f->shortsighted = get_bool(v, "shortSightedMonsters");
    f->graveyard = get_bool(v, "graveyard");
    f->sokoban_rules = get_bool(v, "sokobanRules");
    f->is_maze_lev = get_bool(v, "maze");
    f->is_cavernous_lev = get_bool(v, "cavernous");
    f->arboreal = get_bool(v, "arboreal");
    f->has_town = get_bool(v, "hasTown");
    f->wizard_bones = get_bool(v, "wizardBones");
    f->corrmaze = get_bool(v, "corridorMaze");
    f->rndmongen = get_bool(v, "randomMonsterGeneration");
    f->deathdrops = get_bool(v, "deathDrops");
    f->noautosearch = get_bool(v, "noAutoSearch");
    f->fumaroles = get_bool(v, "fumaroles");
    f->stormy = get_bool(v, "stormy");
    f->temperature = get_int(v, "temperature");
    f->stasis_until = get_long(v, "stasisUntilMove");
}

/* one cell of the map's columns (an absent column is its default) */
struct cellref {
    struct jv *columns;
    int i;
};

static struct jv *
column_cell(const char *k, void *arg)
{
    struct cellref *c = (struct cellref *) arg;

    return json_element(json_member(c->columns, k), c->i);
}

static void
read_map(struct jv *map)
{
    struct jv *cols = json_member(map, "columns"), *mem = json_member(map, "memory"),
              *glyphs = json_member(mem, "rememberedGlyph"),
              *seen = json_member(mem, "lastSeenTerrain");
    struct cellref c;
    coordxy x, y;
    const char *s;

    c.columns = cols;
    for (y = 0; y < ROWNO; y++)
        for (x = 0; x < COLNO; x++) {
            struct rm *lev = &levl[x][y];
            schar typ;
            int fl, horizontal, t;

            c.i = y * COLNO + x;
            unproject(column_cell, &c, &typ, &fl, &horizontal);
            lev->typ = typ;
            lev->flags = fl;
            lev->horizontal = horizontal;
            lev->candig = jnum(column_cell(typ == SDOOR ? "arborealSecretDoor"
                                                        : "digDownAllowed",
                                           &c)) != 0;
            lev->lit = jnum(column_cell("lit", &c)) != 0;
            lev->waslit = jnum(column_cell("wasLit", &c)) != 0;
            lev->seenv = (int) jnum(column_cell("seenDirections", &c));
            lev->edge = jnum(column_cell("roomEdge", &c)) != 0;
            if ((s = jstr(column_cell("roomMembershipSearch", &c))) != 0)
                lev->roomno = key_value(LSK_ROOMSEARCH, s, NO_ROOM);
            else if (column_cell("room", &c)->t == 's')
                lev->roomno = id_number(column_cell("room", &c)) + ROOMOFFSET;
            else
                lev->roomno = NO_ROOM;
            lev->glyph = glyphs->t == 'a' ? read_remembered_glyph(json_element(glyphs, c.i))
                                          : GLYPH_UNEXPLORED;
            t = key_index(LSK_TERRAIN, jstr(json_element(seen, c.i)));
            svl.lastseentyp[x][y] = t < 0 ? STONE : t;
        }
}

static void
read_rooms(struct jv *L)
{
    struct jv *rooms = json_member(L, "rooms"), *order = json_member(L, "roomOrder");
    int k, i;

    svn.nroom = gn.nsubroom = 0;
    for (k = 0; k < jlen(order); k++) {
        int slot = (int) id_number(json_element(order, k));
        struct jv *r = &absent;
        struct mkroom *m;

        for (i = 0; i < jlen(rooms); i++)
            if (id_number(json_member(&rooms->v[i], "id")) == slot)
                r = &rooms->v[i];
        if (slot < 0 || slot >= SIZE(svr.rooms))
            continue;
        m = &svr.rooms[slot];
        (void) memset(m, 0, sizeof *m);
        read_rect(json_member(r, "bounds"), &m->lx, &m->ly, &m->hx, &m->hy);
        m->rtype = key_index(LSK_ROOMTYPE, get_str(r, "type"));
        m->orig_rtype = key_index(LSK_ROOMTYPE, get_str(r, "originalType"));
        m->rlit = get_bool(r, "lit");
        m->needfill = get_bool(r, "needsFilling")
                          ? (json_member(r, "fillingMode")->t == 's' ? 2 : 1) : 0;
        m->needjoining = get_bool(r, "needsJoining");
        m->fdoor = get_int(r, "firstDoorIndex");
        m->doorct = get_int(r, "doorCount");
        m->irregular = get_bool(r, "irregular");
        m->roomnoidx = get_int(r, "roomNumberIndex");
        m->nsubrooms = 0;
        for (i = 0; i < jlen(json_member(r, "subrooms")) && i < MAX_SUBROOMS; i++)
            m->sbrooms[m->nsubrooms++]
                = &svr.rooms[id_number(json_element(json_member(r, "subrooms"), i))];
        if (slot <= MAXNROFROOMS)
            svn.nroom++;
        else
            gn.nsubroom++;
    }
    svr.rooms[svn.nroom].hx = -1;
    gs.subrooms[gn.nsubroom].hx = -1;
}

static void
read_doors(struct jv *doors)
{
    int i, n = jlen(doors);

    if (n > svd.doors_alloc) {
        free(svd.doors);
        svd.doors = (coord *) alloc(n * sizeof (coord));
        svd.doors_alloc = n;
    }
    for (i = 0; i < n; i++) {
        svd.doors[i].x = (coordxy) jnum(json_element(json_element(doors, i), 0));
        svd.doors[i].y = (coordxy) jnum(json_element(json_element(doors, i), 1));
    }
    gd.doorindex = n;
}

/* the ID's entry in an entity map, by its key */
static struct jv *
entry(struct jv *map, const char *prefix, long id)
{
    char b[64];

    Sprintf(b, "%s:%ld", prefix, id);
    return json_member(map, b);
}

/* an object chain in a list's order (the IDs in `ids`) */
static struct obj *
chain_objects(struct jv *ids, int where, struct monst *carrier,
              struct obj *container)
{
    struct obj *head = 0, **tail = &head, *o;
    int i;

    for (i = 0; i < jlen(ids); i++) {
        if (!(o = OBJ_BY_ID(id_number(json_element(ids, i)))))
            continue;
        o->where = where;
        o->ocarry = carrier;
        if (container)
            o->ocontainer = container;
        o->nobj = 0;
        *tail = o, tail = &o->nobj;
    }
    return head;
}

/* every object made from a part: containers get their contents */
static void
read_objects(struct jv *objs)
{
    int i;

    for (i = 0; i < jlen(objs); i++)
        (void) read_object(&objs->v[i]);
    for (i = 0; i < jlen(objs); i++) {
        struct jv *r = &objs->v[i];
        struct obj *o = OBJ_BY_ID(id_number(json_member(r, "id")));

        read_object_monster(o, r);
        o->cobj = chain_objects(json_member(r, "contents"), OBJ_CONTAINED,
                                (struct monst *) 0, o);
    }
}

/* monsters made from a part, with their inventories and weapons */
static void
read_monsters(struct jv *mons)
{
    int i;

    for (i = 0; i < jlen(mons); i++) {
        struct jv *r = &mons->v[i];
        struct monst *m = read_monster(r, FALSE);

        m->minvent = chain_objects(json_member(r, "inventory"), OBJ_MINVENT, m,
                                   (struct obj *) 0);
        m->mw = OBJ_BY_ID(id_number(json_member(r, "wielded")));
    }
}

static void
read_traps(struct jv *traps, struct jv *order)
{
    struct trap **tail = &gf.ftrap;
    int i;

    for (i = 0; i < jlen(order); i++) {
        const char *id = jstr(json_element(order, i));
        struct jv *r = json_member(traps, id ? id : "");
        struct trap *t = newtrap();

        (void) memset(t, 0, sizeof *t);
        t->tx = get_x(r, "position"), t->ty = get_y(r, "position");
        t->ttyp = key_index(LSK_TRAP, get_str(r, "type"));
        level_of(json_member(r, "destinationLevel"), &t->dst);
        t->tseen = get_bool(r, "seen");
        t->once = get_bool(r, "triggeredOnce");
        t->madeby_u = get_bool(r, "madeByHero");
        if (json_member(r, "destinationPosition")->t == 'a') {
            t->teledest.x = get_x(r, "destinationPosition");
            t->teledest.y = get_y(r, "destinationPosition");
        }
        if (json_member(r, "launchPosition")->t == 'a') {
            t->launch.x = get_x(r, "launchPosition");
            t->launch.y = get_y(r, "launchPosition");
            t->launch2.x = get_x(r, "secondaryLaunchPosition");
            t->launch2.y = get_y(r, "secondaryLaunchPosition");
        }
        if (t->ttyp == PIT || t->ttyp == SPIKED_PIT)
            t->conjoined = get_int(r, "adjacentPitMask");
        if (t->ttyp == SQKY_BOARD)
            t->tnote = get_int(r, "noteIndex");
        *tail = t, tail = &t->ntrap;
    }
    *tail = 0;
}

static void
read_engravings(struct jv *engrs, struct jv *order)
{
    static const char *const types[] = { "", "dust", "engraving", "burn",
                                         "mark", "blood", "headstone" };
    int i;

    /* make_engr_at() puts each new one first */
    for (i = jlen(order) - 1; i >= 0; i--) {
        const char *id = jstr(json_element(order, i));
        struct jv *r = json_member(engrs, id ? id : "");
        const char *txt[text_states], *full[text_states];
        unsigned smem = 1;
        int k;
        struct engr *e;

        txt[actual_text] = get_str(r, "actualText");
        txt[remembered_text] = get_str(r, "rememberedText");
        txt[pristine_text] = get_str(r, "pristineText");
        /* the storage keeps any wiped-off prefix (9.2 recoverableText) */
        full[actual_text] = get_str(r, "recoverableText");
        full[remembered_text] = get_str(r, "recoverableRememberedText");
        full[pristine_text] = 0;
        for (k = 0; k < text_states; k++) {
            if (!txt[k])
                txt[k] = "";
            if (!full[k] || strlen(full[k]) < strlen(txt[k]))
                full[k] = txt[k];
            if (strlen(full[k]) + 1 > smem)
                smem = (unsigned) strlen(full[k]) + 1;
        }
        e = newengr(smem * 3);
        (void) memset(e, 0, smem * 3 + sizeof (struct engr));
        e->nxt_engr = head_engr;
        head_engr = e;
        e->engr_x = get_x(r, "position"), e->engr_y = get_y(r, "position");
        for (k = 0; k < text_states; k++) {
            char *base = engr_text_space(e) + k * smem;

            Strcpy(base, full[k]);
            e->engr_txt[k] = base + strlen(full[k]) - strlen(txt[k]);
        }
        e->engr_time = get_long(r, "completionMove");
        k = key_index_in(types, SIZE(types), get_str(r, "type"));
        e->engr_type = k < 0 ? DUST : k;
        e->engr_szeach = smem;
        e->engr_alloc = smem * 3;
        e->guardobjects = get_bool(r, "guardsObjects");
        e->nowipeout = get_bool(r, "wipeproof");
        e->eread = get_bool(r, "read");
        e->erevealed = get_bool(r, "revealed");
    }
}

static void
read_stairs(struct jv *stairs, struct jv *order)
{
    int i;

    /* stairway_add() puts each new one first */
    for (i = jlen(order) - 1; i >= 0; i--) {
        const char *id = jstr(json_element(order, i));
        struct jv *r = json_member(stairs, id ? id : "");
        d_level to;

        level_of(json_member(r, "destinationLevel"), &to);
        stairway_add(get_x(r, "position"), get_y(r, "position"), get_bool(r, "up"),
                     get_bool(r, "ladder"), &to);
        gs.stairs->u_traversed = get_bool(r, "traversedByHero");
    }
}

/* the light sources a part lists, in their chain order */
static void
read_light_sources(struct jv *lights, struct jv *order)
{
    int i;

    /* new_light_source() puts each new one first */
    for (i = jlen(order) - 1; i >= 0; i--) {
        const char *id = jstr(json_element(order, i));
        struct jv *r, *t;
        anything any;
        coordxy x = 0, y = 0;

        if (!id) {  /* a reference: "<part>#/entities/lightSources/<id>" */
            id = jstr(json_member(json_element(order, i), "$ref"));
            id = id ? strrchr(id, '/') + 1 : "";
        }
        r = json_member(lights, id);
        t = json_member(r, "target");
        any = cg.zeroany;
        if (get_bool(r, "heroAttached")) {
            any.a_monst = &gy.youmonst;
            x = u.ux, y = u.uy;
            new_light_source(x, y, get_int(r, "radius"), LS_MONSTER, &any);
        } else if (!strncmp(id, "light:object:", 13)) {
            struct obj *o = OBJ_BY_ID(id_number(t));

            if (!o)
                continue;
            any.a_obj = o;
            (void) get_obj_location(o, &x, &y, CONTAINED_TOO | BURIED_TOO);
            new_light_source(x, y, get_int(r, "radius"), LS_OBJECT, &any);
        } else {
            struct monst *m = MON_BY_ID(id_number(t));

            if (!m)
                continue;
            any.a_monst = m;
            new_light_source(m->mx, m->my, get_int(r, "radius"), LS_MONSTER, &any);
        }
    }
}

static void
read_exclusions(struct jv *zones)
{
    static const char *const types[] = {
        "down stair", "up stair", "portal", "branch", "teleport",
        "up teleport", "down teleport", "monster generation"
    };
    struct exclusion_zone **tail = &sve.exclusion_zones;
    int i, t;

    for (i = 0; i < jlen(zones); i++) {
        struct jv *z = json_element(zones, i);
        struct exclusion_zone *ez
            = (struct exclusion_zone *) alloc(sizeof *ez);

        t = key_index_in(types, SIZE(types), get_str(z, "type"));
        ez->zonetype = t < 0 ? LR_TELE : t;
        read_rect(json_member(z, "rectangle"), &ez->lx, &ez->ly, &ez->hx, &ez->hy);
        ez->next = 0;
        *tail = ez, tail = &ez->next;
    }
}

static void
read_cemetery(struct jv *cems)
{
    struct cemetery **tail = &svl.level.bonesinfo;
    int i;

    for (i = 0; i < jlen(cems); i++) {
        struct jv *r = json_element(cems, i);
        struct cemetery *c = (struct cemetery *) alloc(sizeof *c);
        const char *s;

        (void) memset(c, 0, sizeof *c);
        Strcpy(c->who, (s = get_str(r, "who")) ? s : "");
        Strcpy(c->how, (s = get_str(r, "deathReason")) ? s : "");
        Strcpy(c->when, (s = get_str(r, "deathDatetime")) ? s : "");
        c->frpx = get_x(r, "position"), c->frpy = get_y(r, "position");
        c->bonesknown = get_bool(r, "known");
        *tail = c, tail = &c->next;
    }
}

static void
read_shop_damage(struct jv *dmgs)
{
    struct damage **tail = &svl.level.damagelist;
    int i;

    for (i = 0; i < jlen(dmgs); i++) {
        struct jv *r = json_element(dmgs, i);
        struct damage *d = (struct damage *) alloc(sizeof *d);
        int fl;

        (void) memset(d, 0, sizeof *d);
        d->when = get_long(r, "createdMove");
        d->cost = get_long(r, "repairCost");
        d->place.x = get_x(r, "position"), d->place.y = get_y(r, "position");
        read_terrain_flag_state(json_member(r, "originalTerrain"), &d->typ, &fl);
        d->flags = (uchar) fl;
        *tail = d, tail = &d->next;
    }
}

/* ai.mazesofmenace.phase2.map-descriptions.v1 */
static void
read_map_descriptions(struct jv *ext)
{
    struct jv *ds = json_member(json_member(ext, "ai.mazesofmenace.phase2.map-descriptions.v1"),
                      "descriptions");
    int i, k;

    for (i = 0; i < jlen(ds); i++) {
        struct jv *d = json_element(ds, i);
        const char *g = get_str(d, "glyph");
        int sym = 0, color = NO_COLOR;

        if (g && g[0] && !g[1]) {
            sym = -(int) (unsigned char) g[0];
        } else if (g) {
            for (k = 0; loadsyms[k].range; k++)
                if (loadsyms[k].range == SYM_PCHAR
                    && !strcmp(loadsyms[k].name, g))
                    sym = loadsyms[k].idx + 1;
        }
        if (get_str(d, "color")) { /* a color option name or alias */
            color = match_str2clr((char *) get_str(d, "color"), TRUE);
            if (color == CLR_MAX)
                color = NO_COLOR;
        }
        (void) ext_op_set_description(get_x(d, "position"), get_y(d, "position"),
                                      get_str(d, "text"), sym, color);
    }
}

extern NhRegion *livesnap_add_gas_cloud(NhRect *, int, int);   /* region.c */

/* 9.7: the level's gas clouds, in table order; `moves` is when the level
   was last active (expirationMove is that plus the time to live) */
static void
read_regions(struct jv *regions, struct jv *order, long moves)
{
    int i, k;

    for (i = 0; i < jlen(order); i++) {
        const char *id = jstr(json_element(order, i)), *s;
        struct jv *r = json_member(regions, id ? id : ""), *rects = json_member(r, "rectangles"),
                  *a = json_member(r, "attachment"), *mons = json_member(r, "monstersInside");
        NhRect *rr = (NhRect *) alloc((jlen(rects) + 1) * sizeof (NhRect));
        NhRegion *reg;
        int cap;

        for (k = 0; k < jlen(rects); k++) {
            struct jv *x = json_element(rects, k);

            rr[k].lx = get_int(x, "lowX"), rr[k].hx = get_int(x, "highX");
            rr[k].ly = get_int(x, "lowY"), rr[k].hy = get_int(x, "highY");
        }
        reg = livesnap_add_gas_cloud(rr, jlen(rects), get_int(r, "damage"));
        free(rr);
        s = get_str(a, "kind");
        reg->attach_2_u = s && !strcmp(s, "hero");
        reg->attach_2_m = (s && !strcmp(s, "monster"))
                              ? (unsigned) id_number(json_member(a, "monster")) : 0;
        reg->enter_msg = (s = get_str(r, "enterMessage")) ? dupstr(s) : 0;
        reg->leave_msg = (s = get_str(r, "leaveMessage")) ? dupstr(s) : 0;
        reg->ttl = json_member(r, "expirationMove")->t == 's' || json_member(r, "expirationMove")->t == 'n'
                       ? get_long(r, "expirationMove") - moves : -1L;
        reg->player_flags = (get_bool(r, "heroInside") ? REG_HERO_INSIDE : 0)
                            | (get_bool(r, "blamedOnHero") ? 0 : REG_NOT_HEROS);
        free(reg->monsters);
        cap = get_int(r, "monsterRosterCapacity");
        if (cap < jlen(mons))
            cap = jlen(mons);
        reg->max_monst = cap;
        reg->monsters = cap ? (unsigned *) alloc(cap * sizeof (unsigned)) : 0;
        reg->n_monst = jlen(mons);
        for (k = 0; k < reg->n_monst; k++)
            reg->monsters[k] = (unsigned) id_number(json_element(mons, k));
        reg->visible = get_bool(r, "visible");
    }
}

/* Floor monsters and objects of a level onto the map, in their orders. */
static void
place_level_entities(struct jv *L)
{
    struct jv *ord = json_member(L, "ordering"), *piles = json_member(ord, "piles");
    struct monst *m, **mtail = &fmon;
    struct obj *o;
    int i, k;

    for (i = 0; i < jlen(json_member(ord, "monsters")); i++) {
        if (!(m = MON_BY_ID(id_number(json_element(json_member(ord, "monsters"), i)))))
            continue;
        m->nmon = 0;
        *mtail = m, mtail = &m->nmon;
        if (m->mx && !(m->mstate & (MON_DETACH | MON_MIGRATING)))
            svl.level.monsters[m->mx][m->my] = m;
    }
    fobj = chain_objects(json_member(ord, "floorObjects"), OBJ_FLOOR,
                         (struct monst *) 0, (struct obj *) 0);
    svl.level.buriedobjlist = chain_objects(json_member(ord, "buriedObjects"),
                                            OBJ_BURIED, (struct monst *) 0,
                                            (struct obj *) 0);
    for (i = 0; i < jlen(piles); i++) {
        struct jv *p = json_element(piles, i), *ids = json_member(p, "objects");
        coordxy x = get_x(p, "at"), y = get_y(p, "at");
        struct obj **tail = &svl.level.objects[x][y];

        for (k = 0; k < jlen(ids); k++) {
            if (!(o = OBJ_BY_ID(id_number(json_element(ids, k)))))
                continue;
            o->ox = x, o->oy = y;
            *tail = o, tail = &o->nexthere;
        }
        *tail = 0;
    }
    for (o = svl.level.buriedobjlist; o; o = o->nobj) {
        struct jv *r = entry(json_member(json_member(L, "entities"), "objects"), "object", o->o_id);

        o->ox = get_x(r, "position"), o->oy = get_y(r, "position");
    }
}

/* 9.6: the level's long worms, their segments put on the map */
static void
read_worms(struct jv *worms)
{
    static coord segs[COLNO * ROWNO];
    int i, k;

    for (i = 0; i < jlen(worms); i++) {
        struct jv *w = &worms->v[i], *sg = json_member(w, "segments");
        struct monst *m = MON_BY_ID(id_number(json_member(w, "monster")));
        int n = jlen(sg) < SIZE(segs) ? jlen(sg) : SIZE(segs);

        if (!m || !m->wormno)
            continue;
        for (k = 0; k < n; k++) {
            segs[k].x = (coordxy) jnum(json_element(json_element(sg, k), 0));
            segs[k].y = (coordxy) jnum(json_element(json_element(sg, k), 1));
        }
        livesnap_set_worm(m, segs, n, get_long(w, "nextGrowthMove"));
    }
}

/* Build a level from its document as the level in memory (u.uz is its
   address).  Its timers, which the global part schedules, come later. */
static void
read_level(struct jv *L)
{
    struct jv *ents = json_member(L, "entities"), *ord = json_member(L, "ordering"),
              *track = json_member(L, "heroTrack");
    int i, cap;
    coord *slots;
    int count, next;

    clear_level_structures();
    read_level_flags(json_member(L, "flags"));
    read_dest(json_member(json_member(L, "arrival"), "upDestination"), &svu.updest);
    read_dest(json_member(json_member(L, "arrival"), "downDestination"), &svd.dndest);
    read_map(json_member(L, "map"));
    read_doors(json_member(L, "doors"));
    read_rooms(L);
    read_objects(json_member(ents, "objects"));
    read_monsters(json_member(ents, "monsters"));
    place_level_entities(L);
    read_worms(json_member(ents, "worms"));
    read_traps(json_member(ents, "traps"), json_member(ord, "traps"));
    read_engravings(json_member(ents, "engravings"), json_member(ord, "engravings"));
    read_stairs(json_member(ents, "stairs"), json_member(ord, "stairs"));
    read_cemetery(json_member(ents, "cemetery"));
    read_shop_damage(json_member(ents, "shopDamage"));
    read_exclusions(json_member(L, "exclusions"));
    for (i = 0; i < jlen(json_member(L, "rooms")); i++) {
        struct jv *r = &json_member(L, "rooms")->v[i];
        long slot = id_number(json_member(r, "id"));

        if (slot >= 0 && slot < SIZE(svr.rooms))
            svr.rooms[slot].resident = MON_BY_ID(id_number(json_member(r, "resident")));
    }
    cap = get_int(L, "regionAllocationCapacity");
    if (cap > 0) {
        gr.regions = (NhRegion **) alloc(cap * sizeof (NhRegion *));
        gm.max_regions = cap;
    }
    read_regions(json_member(ents, "regions"), json_member(ord, "regions"), get_long(L, "lastActiveMove"));
    livesnap_hero_track(&count, &next, &slots);
    for (i = 0; i < 100; i++) {
        slots[i].x = (coordxy) jnum(json_element(json_element(json_member(track, "slots"), i), 0));
        slots[i].y = (coordxy) jnum(json_element(json_element(json_member(track, "slots"), i), 1));
    }
    livesnap_set_hero_track(get_int(track, "count"), get_int(track, "nextIndex"));
    read_light_sources(json_member(ents, "lightSources"), json_member(ord, "lightSources"));
}

/* ---- 4.2-4.6: identity, time, RNG, player, gameplay flags ----------------- */

extern isaac64_ctx *livesnap_rng_context(int which);   /* rnd.c: 0 core, 1 disp */

static void
read_identity(struct jv *v)
{
    svc.context.ident = (unsigned) get_long(v, "nextEntity");
    svt.timer_id = (unsigned long) get_long(v, "nextTimer");
    gh.hero_seq = get_long(v, "heroSequence");
}

static void
read_rng_stream(struct jv *v, isaac64_ctx *c)
{
    int i;

    c->a = jhex(json_member(v, "accumulator"));
    c->b = jhex(json_member(v, "lastResult"));
    c->c = jhex(json_member(v, "counter"));
    c->n = get_int(v, "remaining");
    for (i = 0; i < ISAAC64_SZ; i++) {
        c->m[i] = jhex(json_element(json_member(v, "memory"), i));
        c->r[i] = jhex(json_element(json_member(v, "results"), i));
    }
}

/* the player's choices, before the game is set up from them */
static void
read_character(struct jv *p, struct jv *gameplay_flags)
{
    const char *s;
    int i;

    Strcpy(svp.plname, (s = get_str(p, "name")) ? s : "");
    if ((i = key_index(LSK_ROLE, get_str(p, "role"))) >= 0)
        flags.initrole = i;
    if ((i = key_index(LSK_RACE, get_str(p, "race"))) >= 0)
        flags.initrace = i;
    flags.initgend = (s = get_str(p, "initialGender")) && !strcmp(s, "female");
    for (i = 0; i < ROLE_ALIGNS; i++)
        if (aligns[i].value == align_of(get_str(p, "alignment")))
            flags.initalign = i;
    flags.pantheon = key_index(LSK_PANTHEON,
                           get_str(gameplay_flags, "selectedPantheon"));
}

/* The rest of PlayerIdentity.  The rc file sets pettype, which a game
   cannot change (preferredPet null stands for "none" and "random"). */
static void
read_player(struct jv *p)
{
    const char *s;

    /* named now, so plnamesuffix() does not ask (read_character() sets
       it again, past the suffix stripping) */
    Strcpy(svp.plname, (s = get_str(p, "name")) ? s : "");
    flags.female = (s = get_str(p, "gender")) && !strcmp(s, "female");
    Strcpy(svp.pl_character, (s = get_str(p, "characterCode")) ? s : "");
    Strcpy(gd.dogname, (s = get_str(p, "dogName")) ? s : "");
    Strcpy(gc.catname, (s = get_str(p, "catName")) ? s : "");
    Strcpy(gh.horsename, (s = get_str(p, "horseName")) ? s : "");
    Strcpy(svp.pl_fruit, (s = get_str(p, "fruitName")) ? s : "");
}

/* the index of k in a null-terminated key list, or -1 */
static int
zkey(const char *const *t, const char *k)
{
    int i;

    for (i = 0; k && t[i]; i++)
        if (!strcmp(t[i], k))
            return i;
    return -1;
}

static void
read_class_list(struct jv *a, char *classes, int size)
{
    int i, n = 0, c;

    for (i = 0; i < jlen(a) && n < size - 1; i++)
        if ((c = key_index(LSK_OBJCLASS, jstr(json_element(a, i)))) >= 0)
            classes[n++] = (char) c;
    classes[n] = '\0';
}

static char
disclosure_char(const char *s)
{
    static const char *const names[] = {
        "never", "always", "prompt yes", "prompt no",
        "always choose order", "prompt choose order", 0
    };
    int i = zkey(names, s);

    return i < 0 ? 'n' : "-+yn#?"[i];
}

static void
read_disclosure(struct jv *d)
{
    static const char *const slots[] = { "inventory", "attributes",
                                         "vanquished", "genocided",
                                         "conduct", "overview" };
    int i;

    for (i = 0; i < SIZE(slots); i++)
        flags.end_disclose[i] = disclosure_char(get_str(d, slots[i]));
    flags.end_disclose[i] = '\0';
}

/* "major.minor.patch", or "" for none */
static unsigned long
version_bits(const char *s)
{
    unsigned long maj = 0, min = 0, patch = 0;

    if (!s || sscanf(s, "%lu.%lu.%lu", &maj, &min, &patch) != 3)
        return 0;
    return (maj << 24) | (min << 16) | (patch << 8);
}

static void
read_direction_layout(const char *s)
{
    static const char *const pads[] = {
        "numeric keypad", "numeric keypad with pc compatibility",
        "phone keypad", "phone keypad with pc compatibility", 0
    };
    int i = zkey(pads, s);

    iflags.num_pad = i >= 0;
    iflags.num_pad_mode = i >= 0 ? i : (s && !strcmp(s, "vi with y-z swap"));
}

/* The options a game can change while it runs; the launch config's rc,
   which must match the record's, set the rest. */
static void
read_gameplay_flags(struct jv *g)
{
    boolean pad = iflags.num_pad, rest = flags.rest_on_space;
    int pad_mode = iflags.num_pad_mode;
    const char *s;

    flags.acoustics = get_bool(g, "acoustics");
    flags.autodig = get_bool(g, "autoDig");
    flags.autoquiver = get_bool(g, "autoQuiver");
    flags.autoopen = get_bool(g, "autoOpen");
    flags.beginner = get_bool(g, "beginner");
    flags.biff = get_bool(g, "mailEnabled");
    flags.bones = get_bool(g, "bonesEnabled");
    flags.confirm = get_bool(g, "confirmTameAttack");
    flags.debug = get_bool(g, "debugMode");
    flags.explore = get_bool(g, "exploreMode");
    flags.help = get_bool(g, "helpEnabled");
    flags.tips = get_bool(g, "tipsEnabled");
    flags.tutorial = get_bool(g, "tutorialEnabled");
    flags.ignintr = get_bool(g, "ignoreInterrupts");
    flags.ins_chkpt = get_bool(g, "insuranceCheckpoint");
    flags.invlet_constant = get_bool(g, "constantInventoryLetters");
    flags.mention_decor = get_bool(g, "mentionDecor");
    flags.mention_walls = get_bool(g, "mentionWalls");
    flags.nap = get_bool(g, "timedDelay");
    flags.nopick_dropped = !get_bool(g, "pickupDropped");
    flags.pickup = get_bool(g, "pickup");
    flags.pickup_stolen = get_bool(g, "pickupStolen");
    flags.pickup_thrown = get_bool(g, "pickupThrown");
    flags.pushweapon = get_bool(g, "pushOldWeapon");
    flags.quick_farsight = get_bool(g, "quickFarsight");
    flags.rest_on_space = get_bool(g, "restOnSpace");
    flags.safe_dog = get_bool(g, "safePet");
    flags.safe_wait = get_bool(g, "safeWait");
    iflags.cmdassist = get_bool(g, "commandAssistance");
    iflags.fireassist = get_bool(g, "fireAssist");
    iflags.autodescribe = get_bool(g, "autoDescribe");
    iflags.status_updates = get_bool(g, "statusUpdates");
    flags.armorstatus = get_bool(g, "armorStatus");
    flags.dark_room = get_bool(g, "darkRoom");
    flags.goldX = get_bool(g, "goldUsesUnknownClass");
    flags.implicit_uncursed = get_bool(g, "implicitUncursed");
    flags.lit_corridor = get_bool(g, "litCorridor");
    flags.end_own = get_bool(g, "showOwnScores");
    flags.showexp = get_bool(g, "showExperience");
    flags.showscore = get_bool(g, "showScore");
    flags.showvers = get_bool(g, "showVersion");
    flags.silent = get_bool(g, "silentBell");
    flags.sortpack = get_bool(g, "sortInventory");
    flags.sparkle = get_bool(g, "sparkleEffects");
    flags.standout = get_bool(g, "standoutMore");
    flags.terrainstatus = get_bool(g, "terrainStatus");
    flags.time = get_bool(g, "showTime");
    flags.tombstone = get_bool(g, "tombstone");
    flags.verbose = get_bool(g, "verboseCombat");
    flags.weaponstatus = get_bool(g, "weaponStatus");
    flags.showrace = get_bool(g, "showHeroAsRace");
    flags.travelcmd = get_bool(g, "travelCommandEnabled");
    flags.made_fruit = get_bool(g, "fruitCreated");
    a11y.accessiblemsg = get_bool(g, "accessibleMessages");
    iflags.altmeta = get_bool(g, "combineMetaEscape");
    iflags.wc_eight_bit_input = get_bool(g, "eightBitInput");
    iflags.extmenu = get_bool(g, "extendedCommandMenu");
    iflags.force_invmenu = get_bool(g, "inventorySelectionMenus");
    iflags.herecmd_menu = get_bool(g, "locationCommandMenu");
    iflags.query_menu = get_bool(g, "queryMenus");
    iflags.wc_popup_dialog = get_bool(g, "popupDialogs");
    iflags.showdamage = get_bool(g, "showDamageMessages");
    iflags.pricequotes = get_bool(g, "showPriceQuotes");
    a11y.mon_notices = get_bool(g, "announceMonsterSpots");
    a11y.mon_movement = get_bool(g, "announceMonsterMovement");
    a11y.glyph_updates = get_bool(g, "announceMapChanges");
    flags.paranoia_bits = get_long(g, "paranoidConfirmations");
    flags.versinfo = get_long(g, "versionComponents");
    flags.autounlock = get_long(g, "autoUnlockActions");
    flags.pile_limit = get_int(g, "pileLimit");
    flags.end_top = get_int(g, "scoreListTop");
    flags.end_around = get_int(g, "scoreListAround");
    flags.pickup_burden = key_index(LSK_BURDEN, get_str(g, "pickupBurden"));
    flags.pantheon = key_index(LSK_PANTHEON, get_str(g, "selectedPantheon"));
    flags.vanq_sortmode = max(0, zkey(LSK_VANQSORT, get_str(g, "vanquishedSort")));
    flags.suppress_alert = version_bits(get_str(g, "suppressAlertsBefore"));
    flags.discosort = "osca"[max(0, zkey(LSK_DISCOSORT,
                                         get_str(g, "discoverySort")))];
    flags.sortloot = "nlf"[max(0, zkey(LSK_LOOTSORT, get_str(g, "lootSort")))];
    read_class_list(json_member(g, "inventoryClassOrder"), flags.inv_order,
                    (int) sizeof flags.inv_order);
    read_class_list(json_member(g, "pickupClasses"), flags.pickup_types,
                    (int) sizeof flags.pickup_types);
    flags.menu_style = key_index(LSK_MENUSTYLE, get_str(g, "menuStyle"));
    flags.lootabc = zkey(LSK_LOOTABC, get_str(g, "lootLetterStyle")) == 1;
    flags.runmode = key_index(LSK_RUNMODE, get_str(g, "runDisplayMode"));
    read_direction_layout(get_str(g, "directionKeyLayout"));
    s = get_str(g, "menuInvertBehavior");
    iflags.menuinvertmode = !s ? 0
                            : !strcmp(s, "skip protected rows when selecting")
                              ? 1
                            : !strcmp(s, "never toggle protected rows") ? 2
                            : 0;
    s = get_str(g, "previousMessageDisplay");
    iflags.prevmsg_window = !s ? 's'
                            : !strcmp(s, "combination") ? 'c'
                            : !strcmp(s, "full history") ? 'f'
                            : !strcmp(s, "reversed history") ? 'r' : 's';
    read_disclosure(json_member(g, "disclosurePolicy"));
    /* the command table follows the layout and rest_on_space, as the
       options menu rebuilds it when they change */
    if (iflags.num_pad != pad || iflags.num_pad_mode != pad_mode) {
        reset_commands(FALSE);
        number_pad(iflags.num_pad ? 1 : 0);
    } else if (flags.rest_on_space != rest) {
        update_rest_on_space();
    }
}

/* ---- 11.1: the dungeon ------------------------------------------------------ */

static void
read_branch_end(struct jv *v, d_level *lev)
{
    const char *k = get_str(v, "kind");

    if (k && !strcmp(k, "level"))
        level_of(json_member(v, "level"), lev);
}

/* A dungeon whose themed-room script has loaded: load it as makerooms()
   does (its draws don't count, the PRNG is set last), then give it the
   recorded order of nhlib.lua's shuffled `align`. */
static void
read_themed_order(int dnum, struct jv *order)
{
    nhl_sandbox_info sbi = { NHL_SB_SAFE, 1 * 1024 * 1024, 0, 1 * 1024 * 1024 };
    lua_State *L;
    int k;

    if (order->t != 'a' || gl.luathemes[dnum] || !*svd.dungeons[dnum].themerms)
        return;
    if (!(L = nhl_init(&sbi)))
        return;
    if (!nhl_loadlua(L, svd.dungeons[dnum].themerms)) {
        nhl_done(L);
        return;
    }
    gl.luathemes[dnum] = (genericptr_t) L;
    iflags.in_lua = FALSE;
    lua_getglobal(L, "align");
    for (k = 0; k < jlen(order) && k < 3; k++) {
        const char *a = jstr(json_element(order, k));

        lua_pushstring(L, !a ? "neutral" : !strcmp(a, "lawful") ? "law"
                          : !strcmp(a, "chaotic") ? "chaos" : "neutral");
        lua_rawseti(L, -2, k + 1);
    }
    lua_pop(L, 1);
}

/* The dungeon tables init_dungeons() made, with the record's numbers
   (its random placements) put in, and its chains in the record's order. */
static void
read_dungeon_state(struct jv *d)
{
    struct jv *dgns = json_member(d, "dungeons"), *brs = json_member(d, "branches"),
              *sps = json_member(d, "specialLevels"), *a = json_member(d, "levelAnchors");
    branch *br, *head = 0, **btail = &head;
    s_level *sl, *shead = 0, **stail = &shead;
    int i, k;
    static const struct {
        const char *key;
        d_level *lev;
    } anchors[] = {
        { "oracle", &oracle_level }, { "medusa", &medusa_level },
        { "castle", &stronghold_level }, { "valley", &valley_level },
        { "sanctum", &sanctum_level }, { "waterPlane", &water_level },
        { "firePlane", &fire_level }, { "airPlane", &air_level },
        { "earthPlane", &earth_level }, { "astralPlane", &astral_level },
        { "questHome", &qstart_level }, { "questLocate", &qlocate_level },
        { "questGoal", &nemesis_level }, { "minesEnd", &mineend_level },
        { "sokobanEnd", &sokoend_level }, { "asmodeus", &asmodeus_level },
        { "baalzebub", &baalzebub_level }, { "bigRoom", &bigroom_level },
        { "fakeWizardPortal", &portal_level }, { "juiblex", &juiblex_level },
        { "knox", &knox_level }, { "orcus", &orcus_level },
        { "rogueLevel", &rogue_level }, { "wizardTower1", &wiz1_level },
        { "wizardTower2", &wiz2_level }, { "wizardTower3", &wiz3_level },
    };

    for (i = 0; i < svn.n_dgns; i++) {
        struct jv *v = json_member(dgns, LSK_DUNGEON[i]);
        dungeon *dg = &svd.dungeons[i];

        if (!v->t)
            continue;
        dg->entry_lev = get_int(v, "entryLevelNumber");
        dg->dunlev_ureached = get_int(v, "reachedLevelNumber");
        dg->num_dunlevs = get_int(v, "levelCount");
        dg->ledger_start = get_int(v, "ledgerStart");
        dg->depth_start = get_int(v, "depthStart");
        if (get_str(v, "themedRooms"))
            Strcpy(dg->themerms, get_str(v, "themedRooms"));
        else
            dg->themerms[0] = 0;
        read_themed_order(i, json_member(v, "themedRoomsAlignmentOrder"));
    }
    /* branches by id, chained in branchOrder */
    for (k = 0; k < jlen(json_member(d, "branchOrder")); k++) {
        long id = id_number(json_element(json_member(d, "branchOrder"), k));
        branch **pp;

        for (pp = &svb.branches; *pp; pp = &(*pp)->next)
            if ((*pp)->id == id)
                break;
        if (!(br = *pp))
            continue;
        *pp = br->next;
        br->next = 0;
        *btail = br, btail = &br->next;
    }
    *btail = svb.branches; /* any the record doesn't name */
    svb.branches = head;
    for (br = svb.branches; br; br = br->next) {
        struct jv *v = entry(brs, "branch", br->id);
        const char *s = get_str(v, "endOrientation");

        if (!v->t)
            continue;
        read_branch_end(json_member(v, "endpointA"), &br->end1);
        read_branch_end(json_member(v, "endpointB"), &br->end2);
        br->end1_up = s && !strcmp(s, "endpoint A upward");
    }
    /* the special levels the record lists, in its order: init_dungeons()
       placed some by chance (the big room), so the chain is the record's */
    for (k = 0; k < jlen(json_member(d, "specialLevelOrder")); k++) {
        struct jv *v = json_member(sps, jstr(json_element(json_member(d, "specialLevelOrder"), k)));
        const char *key = get_str(v, "key"), *s;
        s_level **pp;

        if (!key)
            continue;
        for (pp = &svs.sp_levchn; *pp; pp = &(*pp)->next)
            if (!strcmp((*pp)->proto, key))
                break;
        if ((sl = *pp) != 0) {
            *pp = sl->next;
        } else {
            sl = (s_level *) alloc(sizeof *sl);
            (void) memset(sl, 0, sizeof *sl);
            Strcpy(sl->proto, key);
        }
        sl->next = 0;
        level_of(json_member(v, "level"), &sl->dlevel);
        sl->boneid = (s = get_str(v, "bonesKey")) ? *s : 0;
        sl->rndlevs = get_int(v, "variantCount");
        *stail = sl, stail = &sl->next;
    }
    while ((sl = svs.sp_levchn) != 0) /* not in this game */
        svs.sp_levchn = sl->next, free(sl);
    svs.sp_levchn = shead;
    for (i = 0; i < SIZE(anchors); i++)
        level_of(json_member(a, anchors[i].key), anchors[i].lev);
    if (json_member(d, "invocationPosition")->t == 'a') {
        svi.inv_pos.x = get_x(d, "invocationPosition");
        svi.inv_pos.y = get_y(d, "invocationPosition");
    }
}

/* The generated levels' bits (a part, VISITED) and the overview. */
static void
read_generated_levels(struct jv *gen)
{
    int i;

    for (i = 0; i < jlen(gen); i++) {
        struct jv *v = &gen->v[i];
        long l = id_number(json_member(v, "level"));

        if (l <= 0 || l >= MAXLINFO)
            continue;
        if (get_bool(v, "visited"))
            svl.level_info[l].flags |= VISITED;
    }
}

/* ---- 11.2: knowledge ---------------------------------------------------------- */

static void
read_level_memory(struct jv *v)
{
    static const char *const msalign[] = { "", "chaotic", "neutral", "lawful" };
    mapseen *ms = (mapseen *) alloc(sizeof *ms), **tail;
    struct jv *f = json_member(v, "features"), *fl = json_member(v, "flags"), *rooms = json_member(v, "rooms");
    struct cemetery **ctail;
    const char *s;
    int i;

    (void) memset(ms, 0, sizeof *ms);
    level_of(json_member(v, "level"), &ms->lev);
    ms->feat.nfount = get_int(f, "fountains");
    ms->feat.nsink = get_int(f, "sinks");
    ms->feat.naltar = get_int(f, "altars");
    ms->feat.nthrone = get_int(f, "thrones");
    ms->feat.ngrave = get_int(f, "graves");
    ms->feat.ntree = get_int(f, "trees");
    ms->feat.water = get_int(f, "water");
    ms->feat.lava = get_int(f, "lava");
    ms->feat.ice = get_int(f, "ice");
    ms->feat.nshop = get_int(f, "shops");
    ms->feat.ntemple = get_int(f, "temples");
    i = key_index_in(msalign, SIZE(msalign), get_str(f, "altarAlignment"));
    ms->feat.msalign = i < 0 ? 0 : i;
    s = get_str(f, "shopType");
    ms->feat.shoptype = !s ? 0 : !strcmp(s, "untended") ? SHOPBASE - 1
                        : key_index(LSK_ROOMTYPE, s);
    ms->flags.notreachable = get_bool(fl, "notReachable");
    ms->flags.forgot = get_bool(fl, "forgotten");
    ms->flags.knownbones = get_bool(fl, "knownBones");
    ms->flags.oracle = get_bool(fl, "oracle");
    ms->flags.sokosolved = get_bool(fl, "sokobanSolved");
    ms->flags.bigroom = get_bool(fl, "bigRoom");
    ms->flags.castle = get_bool(fl, "castle");
    ms->flags.castletune = get_bool(fl, "castleTuneKnown");
    ms->flags.valley = get_bool(fl, "valley");
    ms->flags.msanctum = get_bool(fl, "sanctum");
    ms->flags.ludios = get_bool(fl, "ludios");
    ms->flags.roguelevel = get_bool(fl, "rogueLevel");
    ms->flags.quest_summons = get_bool(fl, "questSummons");
    ms->flags.questing = get_bool(fl, "questing");
    ms->flags.vibrating_square = get_bool(fl, "vibratingSquare");
    if ((s = get_str(v, "customName")) != 0) {
        ms->custom = dupstr(s);
        ms->custom_lth = (unsigned) strlen(s);
    }
    for (i = 0; i < jlen(rooms); i++) {
        struct jv *r = json_element(rooms, i);
        long slot = id_number(json_member(r, "room"));

        if (slot >= 0 && slot < SIZE(ms->msrooms)) {
            ms->msrooms[slot].seen = get_bool(r, "seen");
            ms->msrooms[slot].untended = get_bool(r, "untended");
        }
    }
    ctail = &ms->final_resting_place;
    for (i = 0; i < jlen(json_member(v, "finalRestingPlaces")); i++) {
        struct jv *r = json_element(json_member(v, "finalRestingPlaces"), i);
        struct cemetery *c = (struct cemetery *) alloc(sizeof *c);

        (void) memset(c, 0, sizeof *c);
        Strcpy(c->who, (s = get_str(r, "who")) ? s : "");
        Strcpy(c->how, (s = get_str(r, "deathReason")) ? s : "");
        Strcpy(c->when, (s = get_str(r, "deathDatetime")) ? s : "");
        c->frpx = get_x(r, "position"), c->frpy = get_y(r, "position");
        c->bonesknown = get_bool(r, "known");
        *ctail = c, ctail = &c->next;
    }
    if (json_member(v, "knownBranch")->t == 's') {
        branch *br;
        long id = id_number(json_member(v, "knownBranch"));

        for (br = svb.branches; br; br = br->next)
            if (br->id == id)
                ms->br = br;
    }
    /* in dungeon order, as init_mapseen() keeps the chain */
    for (tail = &svm.mapseenchn; *tail; tail = &(*tail)->next)
        if ((*tail)->lev.dnum > ms->lev.dnum
            || ((*tail)->lev.dnum == ms->lev.dnum
                && (*tail)->lev.dlevel > ms->lev.dlevel))
            break;
    ms->next = *tail;
    *tail = ms;
}

static void
read_knowledge(struct jv *k, struct jv *overlays)
{
    struct jv *disc = json_member(k, "objectDiscoveries"), *types = json_member(k, "objectTypeKnowledge"),
              *defs = json_member(overlays, "objectDefinitions"),
              *apps = json_member(overlays, "appearanceDefinitions"), *v;
    int i;
    mapseen *ms;

    /* the shuffled descriptions first (static overlays), then knowledge */
    for (i = 0; i < NUM_OBJECTS; i++) {
        struct objclass *oc = &objects[i];
        int src;

        v = json_member(OBJ_NAME(objects[i]) ? defs : apps, LSK_OBJECT[i] ? LSK_OBJECT[i] : "");
        if (!v->t)
            continue;
        src = json_member(v, "descriptionSource")->t == 's'
                  ? otyp_of(get_str(v, "descriptionSource")) : i;
        oc->oc_descr_idx = src < 0 ? i : src;
        if ((src = key_index(LSK_COLOR, get_str(v, "color"))) >= 0)
            oc->oc_color = src;
        if ((src = key_index(LSK_MATERIAL, get_str(v, "material"))) >= 0)
            oc->oc_material = src;
        oc->oc_tough = get_bool(v, "tough");
        if (oc->oc_class == WAND_CLASS || oc->oc_class == SPBOOK_CLASS) {
            const char *dir = get_str(v, "directionBehavior"); /* wand of nothing */

            if (dir && !strcmp(dir, "non-directional"))
                oc->oc_dir = NODIR;
            else if (dir && !strcmp(dir, "immediate"))
                oc->oc_dir = IMMEDIATE;
            else if (dir && !strcmp(dir, "ray"))
                oc->oc_dir = RAY;
        }
        if (json_member(v, "generationProbability")->t == 'n')
            oc->oc_prob = get_int(v, "generationProbability");
    }
    /* disco[] keeps each class's discoveries in order from bases[class]
       (o_init.c discover_object()) */
    (void) memset(svd.disco, 0, sizeof svd.disco);
    for (i = 0; i < jlen(disc); i++) {
        int otyp = otyp_of(jstr(json_element(disc, i))), d;

        if (otyp <= STRANGE_OBJECT || otyp >= NUM_OBJECTS)
            continue;
        for (d = svb.bases[(int) objects[otyp].oc_class];
             d < NUM_OBJECTS && svd.disco[d]; d++)
            continue;
        if (d < NUM_OBJECTS)
            svd.disco[d] = otyp;
    }
    for (i = 0; i < NUM_OBJECTS + EXT_MAX_OBJS; i++) {
        const char *key = (i < NUM_OBJECTS) ? LSK_OBJECT[i] : (const char *) 0;
        const char *s;

        if (i >= NUM_OBJECTS) {
            extern const char *ext_object_key(int);

            key = ext_object_key(i);
        }
        if (!key || !(v = json_member(types, key))->t)
            continue;
        objects[i].oc_name_known = get_bool(v, "nameKnown");
        objects[i].oc_encountered = get_bool(v, "encountered");
        /* prices seen; null pairs are C's reversed unseen sentinel */
        objects[i].oc_sell_minseen = json_member(v, "sellPriceMinimumSeen")->t == 'z'
                                         ? 0UL - 1UL : (unsigned long) get_long(v, "sellPriceMinimumSeen");
        objects[i].oc_sell_maxseen = json_member(v, "sellPriceMaximumSeen")->t == 'z'
                                         ? 0UL : (unsigned long) get_long(v, "sellPriceMaximumSeen");
        objects[i].oc_buy_minseen = json_member(v, "buyPriceMinimumSeen")->t == 'z'
                                        ? 0UL - 1UL : (unsigned long) get_long(v, "buyPriceMinimumSeen");
        objects[i].oc_buy_maxseen = json_member(v, "buyPriceMaximumSeen")->t == 'z'
                                        ? 0UL : (unsigned long) get_long(v, "buyPriceMaximumSeen");
        free(objects[i].oc_uname), objects[i].oc_uname = 0;
        if ((s = get_str(v, "userName")) != 0)
            objects[i].oc_uname = dupstr(s);
    }
    while ((ms = svm.mapseenchn) != 0) { /* the new game's own */
        svm.mapseenchn = ms->next;
        free(ms->custom), free(ms);
    }
    v = json_member(k, "levelOverview");
    for (i = 0; i < jlen(v); i++)
        read_level_memory(&v->v[i]);
    v = json_member(k, "eggKnowledge");
    for (i = 0; i < jlen(v); i++) {
        int mndx = mndx_of(v->keys[i]);

        if (mndx >= LOW_PM && jnum(&v->v[i]))
            svm.mvitals[mndx].mvflags |= MV_KNOWS_EGG;
    }
}

/* ---- 11.3: progress ------------------------------------------------------------ */

extern void livesnap_set_artifact_bits(int, const boolean *);   /* artifact.c */
extern void livesnap_set_oracles(const int *, int);              /* rumors.c */
extern void livesnap_set_artifact_discovered(int, int);

static void
read_progress(struct jv *p)
{
    struct jv *q = json_member(p, "quest"), *arts = json_member(p, "artifacts"),
              *vit = json_member(p, "monsterVitality"), *v, *k;
    static const char *const formats[] = { "killed by an", "killed by",
                                           "no prefix" };
    static const char *const bit_names[] = {
        "exists", "found", "gift", "wish", "named", "viaDip",
        "levelDefined", "bones", "randomlyGenerated"
    };
    struct kinfo **ktail;
    const char *s;
    int i, b;

    svq.quest_status.first_start = get_bool(q, "firstHomeReached");
    svq.quest_status.met_leader = get_bool(q, "metLeader");
    svq.quest_status.not_ready = get_int(q, "readinessRejections");
    svq.quest_status.pissed_off = get_bool(q, "leaderAngry");
    svq.quest_status.got_quest = get_bool(q, "questAssigned");
    svq.quest_status.killed_leader = get_bool(q, "leaderKilled");
    svq.quest_status.first_locate = get_bool(q, "firstLocateReached");
    svq.quest_status.met_intermed = get_bool(q, "metIntermediary");
    svq.quest_status.got_final = get_bool(q, "finalQuestAssigned");
    svq.quest_status.made_goal = get_int(q, "goalVisits");
    svq.quest_status.met_nemesis = get_bool(q, "metNemesis");
    svq.quest_status.killed_nemesis = get_bool(q, "nemesisKilled");
    svq.quest_status.in_battle = get_bool(q, "fightingNemesis");
    svq.quest_status.cheater = get_bool(q, "cheatingDetected");
    svq.quest_status.touched_artifact = get_bool(q, "touchedArtifact");
    svq.quest_status.offered_artifact = get_bool(q, "offeredArtifact");
    svq.quest_status.got_thanks = get_bool(q, "receivedThanks");
    svq.quest_status.ldrgend = key_index_in(LSK_GENDER, 4, get_str(q, "leaderGender"));
    svq.quest_status.nemgend = key_index_in(LSK_GENDER, 4, get_str(q, "nemesisGender"));
    svq.quest_status.godgend = key_index_in(LSK_GENDER, 4, get_str(q, "deityGender"));
    svq.quest_status.leader_is_dead = get_bool(q, "leaderDead");
    svq.quest_status.leader_m_id = (unsigned) id_number(json_member(q, "leader"));
    for (i = 0; i < jlen(arts); i++) {
        boolean bits[9];
        int a = artifact_of(arts->keys[i]);

        for (b = 0; b < 9; b++)
            bits[b] = get_bool(&arts->v[i], bit_names[b]);
        if (a > 0)
            livesnap_set_artifact_bits(a, bits);
    }
    v = json_member(p, "artifactDiscoveryOrder");
    for (i = 0; i < NROFARTIFACTS + EXT_MAX_ARTS; i++)
        livesnap_set_artifact_discovered(i, i < jlen(v) ? artifact_of(jstr(json_element(v, i)))
                                                   : 0);
    for (i = 0; i < jlen(vit); i++) {
        int mndx = mndx_of(vit->keys[i]);
        struct mvitals *mv;

        if (mndx < LOW_PM)
            continue;
        mv = &svm.mvitals[mndx];
        v = &vit->v[i];
        mv->born = get_int(v, "born");
        mv->died = get_int(v, "died");
        mv->mvflags &= ~(G_GENOD | G_EXTINCT);
        if (get_bool(v, "genocided")) mv->mvflags |= G_GENOD;
        if (get_bool(v, "extinct")) mv->mvflags |= G_EXTINCT;
        mv->seen_close = get_bool(v, "seenClose");
        mv->photographed = get_bool(v, "photographed");
    }
    if ((s = get_str(p, "castleTune")) != 0)
        Strcpy(svt.tune, s);
    /* the oracles still to tell, by their place in the oracle file */
    v = json_member(p, "remainingOracles");
    {
        int *idx = (int *) alloc((unsigned) (jlen(v) + 1) * sizeof (int));

        for (i = 0; i < jlen(v); i++) {
            const char *key = jstr(json_element(v, i));

            idx[i] = !key ? -1 : !strcmp(key, "scornful oracle") ? 0
                     : !strncmp(key, "oracle ", 7) ? atoi(key + 7) : -1;
        }
        livesnap_set_oracles(idx, jlen(v));
        free(idx);
    }
    k = json_member(p, "immediateKiller");
    svk.killer.name[0] = 0;
    if (k->t == 'o') {
        svk.killer.format = key_index_in(formats, 3, get_str(k, "format"));
        Strcpy(svk.killer.name, (s = get_str(k, "name")) ? s : "");
    }
    ktail = &svk.killer.next;
    for (i = 0; i < jlen(json_member(p, "delayedKillers")); i++) {
        struct kinfo *ki = (struct kinfo *) alloc(sizeof *ki);

        k = json_element(json_member(p, "delayedKillers"), i);
        (void) memset(ki, 0, sizeof *ki);
        ki->id = key_index(LSK_PROPERTY, get_str(k, "property"));
        ki->format = key_index_in(formats, 3, get_str(k, "format"));
        Strcpy(ki->name, (s = get_str(k, "name")) ? s : "");
        *ktail = ki, ktail = &ki->next;
    }
}

/* ---- 11.4: fruits ------------------------------------------------------------- */

static void
read_fruits(struct jv *fruits)
{
    struct fruit *f, **tail = &gf.ffruit;
    int i;

    while ((f = gf.ffruit) != 0)
        gf.ffruit = f->nextf, free(f);
    for (i = 0; i < jlen(fruits); i++) {
        struct jv *v = json_element(fruits, i);
        const char *s = get_str(v, "name");

        f = (struct fruit *) alloc(sizeof *f);
        (void) memset(f, 0, sizeof *f);
        f->fid = (int) id_number(json_member(v, "id"));
        Strcpy(f->fname, s ? s : "");
        *tail = f, tail = &f->nextf;
    }
}

/* ---- 12.1: command context ------------------------------------------------ */

/* the function statics a record carries (livesnap.c keeps them) */
extern long livesnap_ate_brains, livesnap_pickmovetime, livesnap_msgmv, livesnap_do_not_annoy;
extern unsigned livesnap_save_hs;
extern boolean livesnap_saved_hs, livesnap_clockwise, livesnap_whatdoes_once;
extern int livesnap_mvl_change;
extern void livesnap_wish_history_put(const char *);   /* zap.c */

static unsigned
oid_of(struct jv *v)
{
    return (unsigned) id_number(v);
}

static void
read_command_context(struct jv *c)
{
    struct context_info *x = &svc.context;
    struct jv *v;
    const char *s;
    int i;

    x->no_of_wizards = get_int(c, "wizardCount");
    x->run = (int) key_value(LSK_RUN, get_str(c, "runMode"), 0);
    x->startingpet_mid = oid_of(json_member(c, "startingPet"));
    x->startingpet_typ = json_member(c, "startingPetSpecies")->t == 's'
                             ? mndx_of(get_str(c, "startingPetSpecies")) : NON_PM;
    x->current_fruit = (int) id_number(json_member(c, "currentFruit"));
    x->mysteryforce = get_int(c, "mysteriousForceCounter");
    x->rndencode = get_int(c, "randomizedEscapeIntroducer");
    x->warnlevel = get_int(c, "warningLevel");
    x->next_attrib_check = get_long(c, "nextAttributeCheckMove");
    x->seer_turn = get_long(c, "nextClairvoyanceMove");
    x->snickersnee_turn = get_long(c, "lastSnickersneeMove");
    x->stethoscope_seq = get_long(c, "lastStethoscopeMove");
    gm.mkot_trap_warn_count = get_int(c, "makeObjectTrapWarningCount");
    x->travel = get_bool(c, "travel");
    x->travel1 = get_bool(c, "firstTravelStep");
    x->forcefight = get_bool(c, "forceFight");
    x->nopick = get_bool(c, "suppressPickup");
    x->made_amulet = get_bool(c, "madeAmulet");
    x->mon_moving = get_bool(c, "monstersMoving");
    x->mv = get_bool(c, "movementInProgress");
    x->bypasses = get_bool(c, "objectBypassesPresent");
    x->door_opened = get_bool(c, "doorOpenedThisMonsterTurn");
    x->resume_wish = get_bool(c, "resumeWish");
    x->tips = get_long(c, "tipsShown");
    Strcpy(x->jingle, (s = get_str(c, "jingle")) ? s : "");
    v = json_member(c, "digging");
    x->digging.effort = get_int(v, "effort");
    level_of(json_member(v, "level"), &x->digging.level);
    x->digging.pos.x = get_x(v, "position"), x->digging.pos.y = get_y(v, "position");
    x->digging.lastdigtime = get_long(v, "lastDigMove");
    x->digging.down = get_bool(v, "down");
    x->digging.chew = get_bool(v, "chewing");
    x->digging.warned = get_bool(v, "warned");
    x->digging.quiet = get_bool(v, "quiet");
    v = json_member(c, "lockAttempt");
    (void) memset(&gx.xlock, 0, sizeof gx.xlock);
    if (v->t == 'o') {
        struct jv *m = json_member(v, "method");

        gx.xlock.usedtime = get_int(v, "usedTurns");
        gx.xlock.chance = get_int(v, "successChance");
        gx.xlock.magic_key = get_bool(v, "magicKey");
        s = get_str(m, get_str(m, "force") ? "force" : "tool");
        gx.xlock.picktyp = !s ? 0 : !strcmp(s, "skeleton key") ? SKELETON_KEY
                           : !strcmp(s, "lock pick") ? LOCK_PICK
                           : !strcmp(s, "credit card") ? CREDIT_CARD
                           : !strcmp(s, "blade") ? 1 : 0;
        gx.xlock.box = OBJ_BY_ID(id_number(json_member(v, "box")));
        if (json_member(v, "door")->t == 'a')
            gx.xlock.door = &levl[get_x(v, "door")][get_y(v, "door")];
    }
    v = json_member(c, "tin");
    x->tin.tin = OBJ_BY_ID(id_number(json_member(v, "object")));
    x->tin.usedtime = get_int(v, "usedTurns");
    x->tin.reqtime = get_int(v, "requiredTurns");
    v = json_member(c, "spellbook");
    x->spbook.book = OBJ_BY_ID(id_number(json_member(v, "object")));
    x->spbook.delay = get_int(v, "remainingDelay");
    v = json_member(c, "takeoff");
    x->takeoff.mask = get_long(v, "remainingMask");
    x->takeoff.what = get_long(v, "currentMask");
    x->takeoff.delay = get_int(v, "remainingDelay");
    x->takeoff.cancelled_don = get_bool(v, "cancelledPuttingOn");
    Strcpy(x->takeoff.disrobing, (s = get_str(v, "verb")) ? s : "");
    v = json_member(c, "meal");
    x->victual.piece = OBJ_BY_ID(id_number(json_member(v, "object")));
    x->victual.usedtime = get_int(v, "usedTurns");
    x->victual.reqtime = get_int(v, "requiredTurns");
    x->victual.nmod = get_int(v, "nutritionPerTurnCode");
    x->victual.canchoke = get_bool(v, "couldChoke");
    x->victual.fullwarn = get_bool(v, "fullWarningGiven");
    x->victual.eating = get_bool(v, "eating");
    x->victual.doreset = get_bool(v, "resetAtTurnEnd");
    v = json_member(c, "engraving");
    Strcpy(x->engraving.text, (s = get_str(v, "text")) ? s : "");
    i = get_int(v, "nextCharacterIndex");
    x->engraving.nextc = i ? x->engraving.text + i : (char *) 0;
    x->engraving.stylus = OBJ_BY_ID(id_number(json_member(v, "stylus")));
    if (!x->engraving.stylus && *x->engraving.text)
        x->engraving.stylus = &hands_obj;   /* engraving with a finger */
    {
        static const char *const types[] = { "", "dust", "engraving", "burn",
                                             "mark", "blood", "headstone" };

        i = key_index_in(types, SIZE(types), get_str(v, "type"));
        x->engraving.type = i < 0 ? 0 : i;
    }
    x->engraving.pos.x = get_x(v, "position"), x->engraving.pos.y = get_y(v, "position");
    x->engraving.actionct = get_int(v, "actionCount");
    v = json_member(c, "warningTarget");
    x->warntype.obj = x->warntype.polyd = 0;
    for (i = 0; i < jlen(json_member(v, "objectTraits")); i++)
        x->warntype.obj |= (unsigned long) key_value(LSK_MIGR_TRAIT,
                                                jstr(json_element(json_member(v, "objectTraits"), i)), 0);
    for (i = 0; i < jlen(json_member(v, "polymorphedTraits")); i++)
        x->warntype.polyd |= (unsigned long) key_value(LSK_MIGR_TRAIT,
                                       jstr(json_element(json_member(v, "polymorphedTraits"), i)), 0);
    x->warntype.speciesidx = json_member(v, "species")->t == 's'
                                 ? mndx_of(get_str(v, "species")) : NON_PM;
    x->warntype.species = ismnum(x->warntype.speciesidx)
                              ? &mons[x->warntype.speciesidx] : 0;
    x->polearm.hitmon = MON_BY_ID(id_number(json_member(json_member(c, "polearm"), "lastTarget")));
    v = json_member(c, "splitObjects");
    x->objsplit.parent_oid = oid_of(json_member(v, "parent"));
    x->objsplit.child_oid = oid_of(json_member(v, "child"));
    v = json_member(c, "tribute");
    x->tribute.enabled = get_bool(v, "enabled");
    x->tribute.bookstock = get_bool(v, "bookStocked");
    x->tribute.Deathnotice = get_bool(v, "deathNoticed");
    v = json_member(c, "novel");
    x->novel.id = oid_of(json_member(v, "object"));
    x->novel.count = get_int(v, "passageCount");
    for (i = 0; i < x->novel.count && i < 30; i++)
        x->novel.pasg[i] = (xint8) jnum(json_element(json_member(v, "passageIndices"), i));
    v = json_member(c, "achievementTracking");
    x->achieveo.mines_prize_oid = oid_of(json_member(v, "minesPrize"));
    x->achieveo.mines_prize_otyp = otyp_of(get_str(v, "minesPrizeType"));
    x->achieveo.soko_prize_oid = oid_of(json_member(v, "sokobanPrize"));
    x->achieveo.soko_prize_otyp = otyp_of(get_str(v, "sokobanPrizeType"));
    x->achieveo.castle_prize_old = oid_of(json_member(v, "castlePrize"));
    x->achieveo.castle_prize_otyp = otyp_of(get_str(v, "castlePrizeType"));
    x->achieveo.minetn_reached = get_bool(v, "minetownReached");
    v = json_member(c, "lifeLists");
    x->lifelist.total_seen_upclose = get_long(v, "seenUpClose");
    x->lifelist.total_photographed = get_long(v, "photographed");

    gb.bldrpush_oid = oid_of(json_member(c, "lastPushedBoulder"));
    gb.bldrpushtime = get_long(c, "lastBoulderPushMessageMove");
    gn.noisetime = get_long(c, "lastMonsterCombatNoiseMove");
    gf.far_noise = get_bool(c, "lastMonsterCombatNoiseWasFar");
    gw.wailmsg = get_long(c, "lastWarningWailMove");
    gf.followmsg = get_long(c, "lastShopkeeperFollowMessageMove");
    gb.bhitpos.x = get_x(c, "lastHitPosition"), gb.bhitpos.y = get_y(c, "lastHitPosition");
    gd.disintegested = get_bool(c, "lastMonsterCorpseDestroyed");
    livesnap_saved_hs = json_member(c, "savedMealHungerCategory")->t == 's';
    livesnap_save_hs = livesnap_saved_hs ? hunger_of(get_str(c, "savedMealHungerCategory")) : 0;
    livesnap_pickmovetime = get_long(c, "lastShopkeeperPickComplaintMove");
    iflags.defer_decor = get_bool(c, "deferredDecorPending");
    go.oldcap = key_index(LSK_BURDEN, get_str(c, "lastReportedBurden"));
    if (go.oldcap < 0)
        go.oldcap = 0;
    gl.lastinvnr = get_int(c, "inventoryLetterCursor");
    if (json_member(c, "rememberedTravelTarget")->t == 'a') {
        iflags.travelcc.x = get_x(c, "rememberedTravelTarget");
        iflags.travelcc.y = get_y(c, "rememberedTravelTarget");
    }
    gd.did_nothing_flag = get_int(c, "unsafeWaitWarningCount");
    ga.already_found_flag = get_int(c, "unsafeSearchWarningCount");

    /* align_shift()'s monster weighting cache (makemon.c) */
    {
        extern long livesnap_align_oldmoves;
        extern s_level *livesnap_align_lev;
        d_level lev;

        livesnap_align_oldmoves = get_long(c, "monsterAlignmentCacheMove");
        level_of(json_member(c, "monsterAlignmentCacheSpecialLevel"), &lev);
        livesnap_align_lev = lev.dlevel ? Is_special(&lev) : (s_level *) 0;
    }

    /* the command a repeat (^A) replays */
    cmdq_clear(CQ_REPEAT);
    v = json_member(c, "repeatCommand");
    for (i = 0; i < jlen(v); i++) {
        struct jv *q = json_element(v, i);
        const char *k = get_str(q, "kind");

        if (!k)
            continue;
        if (!strcmp(k, "key")) {
            cmdq_add_key(CQ_REPEAT, (s = get_str(q, "character")) ? *s : 0);
        } else if (!strcmp(k, "command")) {
            const struct ext_func_tab *ec;

            for (ec = extcmdlist; ec->ef_txt; ec++)
                if ((s = get_str(q, "command")) && !strcmp(ec->ef_txt, s)) {
                    cmdq_add_ec(CQ_REPEAT, ec->ef_funct);
                    break;
                }
        } else if (!strcmp(k, "direction")) {
            struct jv *d = json_member(q, "direction");

            cmdq_add_dir(CQ_REPEAT, get_int(d, "dx"), get_int(d, "dy"), get_int(d, "dz"));
        } else if (!strcmp(k, "user input")) {
            cmdq_add_userinput(CQ_REPEAT);
        } else if (!strcmp(k, "integer")) {
            cmdq_add_int(CQ_REPEAT, get_int(q, "value"));
        }
    }
}

/* ---- 12.2: history ---------------------------------------------------------- */

extern void livesnap_restore_message_history(const char *const *, const long *, int,
                                        boolean, int);    /* topl.c */
extern void livesnap_set_toplines_move(long);

static void
read_history(struct jv *h)
{
    static const char *const kinds[] = {
        "none", "one item here", "tower of flame", "caught in explosion",
        "enveloped in gas", "object glows", "object name only",
        "okay do not die", "back on ground", "growl", "hide under",
        "monster removes item", "not a specific message"
    };
    struct jv *msgs = json_member(h, "messages"), *pend = json_member(h, "pendingMessage"),
              *log = json_member(h, "gameLog"), *v;
    const char **texts;
    long *moves;
    const char *s;
    int i, n = jlen(msgs), k;

    texts = (const char **) alloc((n + 1) * sizeof *texts);
    moves = (long *) alloc((n + 1) * sizeof *moves);
    for (i = 0; i < n; i++) {
        v = json_element(msgs, i);
        texts[i] = (s = get_str(v, "text")) ? s : "";
        moves[i] = json_member(v, "move")->t == 'z' ? -1L : get_long(v, "move");
    }
    livesnap_restore_message_history(texts, moves, n, get_bool(h, "oldestAtNextWrite"),
                                get_int(h, "messageRecallOffset"));
    free(texts), free(moves);
    gt.toplines[0] = 0;
    if (pend->t == 'o') {
        Strcpy(gt.toplines, (s = get_str(pend, "text")) ? s : "");
        livesnap_set_toplines_move(json_member(pend, "move")->t == 'z' ? -1L
                                                       : get_long(pend, "move"));
    }
    Strcpy(gp.prevmsg, (s = get_str(h, "repeatSuppressionMessage")) ? s : "");
    i = key_index_in(kinds, SIZE(kinds), get_str(h, "lastMessageKind"));
    iflags.last_msg = i < 0 ? PLNMSG_UNKNOWN : i;
    gl.last_hider = oid_of(json_member(h, "lastHidingMonster"));
    livesnap_whatdoes_once = get_bool(h, "whatDoesIntroShown");
    if (get_bool(h, "versionInformationInitialized"))
        (void) get_lua_version();
    gs.simple_options_help = get_bool(h, "simpleOptionsHelpEnabled");
    gw.warn_obj_cnt = get_int(h, "warningArtifactVisibleMonsterCount");
    ga.A_first_hint = get_int(h, "autoSelectHintWithoutConfirmationCount");
    ga.A_second_hint = get_int(h, "autoSelectHintWithConfirmationCount");
    livesnap_do_not_annoy = get_long(h, "returningWeaponMessageCooldownMove");
    livesnap_msgmv = get_long(h, "elementalSiegeMessageCooldownMove");
    livesnap_clockwise = (s = get_str(h, "nextCleaverSweepDirection"))
                    && !strcmp(s, "clockwise");
    s = get_str(h, "pendingDelayedShapeChange");
    livesnap_mvl_change = !s ? 0 : !strcmp(s, "polymorph") ? 1
                     : !strcmp(s, "lycanthropy") ? 2 : 0;
    livesnap_ate_brains = get_long(h, "lastCannibalismCheckMove");
    i = key_index(LSK_TERRAIN, get_str(h, "lastMentionedDecor"));
    iflags.prev_decor = i < 0 ? STONE : i;
    for (i = 0; i < jlen(log); i++) {
        long fl = 0;

        v = json_element(log, i);
        for (k = 0; k < jlen(json_member(v, "attributes")); k++)
            fl |= key_value(LSK_GAMELOG, jstr(json_element(json_member(v, "attributes"), k)), 0);
        gamelog_add(fl, get_long(v, "move"), (s = get_str(v, "text")) ? s : "");
    }
    for (i = 0; i < jlen(json_member(h, "wishHistory")); i++)
        livesnap_wish_history_put(jstr(json_element(json_member(h, "wishHistory"), i)));
}

/* ---- timers ---------------------------------------------------------------- */

/* The scheduled timers whose target is ready (an object made, or a spot on
   the level being built), appended in the queue's order; each is taken
   once.  A level's own timers go into its level file with it. */
static void
read_timers(struct jv *timers, struct jv *queue, boolean *taken,
            const char *level)
{
    timer_element **tail = &gt.timer_base;
    int i;

    while (*tail)
        tail = &(*tail)->next;
    for (i = 0; i < jlen(queue); i++) {
        struct jv *r = json_member(timers, jstr(json_element(queue, i)) ? jstr(json_element(queue, i)) : "");
        struct jv *t = json_member(r, "target");
        timer_element *te;
        anything arg;
        short kind;

        if (taken[i] || !r->t)
            continue;
        kind = (short) key_value(LSK_TIMERKIND, get_str(r, "kind"), TIMER_OBJECT);
        arg = cg.zeroany;
        if (kind == TIMER_OBJECT) {
            if (!(arg.a_obj = OBJ_BY_ID(id_number(t))))
                continue;
        } else {
            const char *at = get_str(t, "level");

            if (!at || !level || strcmp(at, level))
                continue;
            arg.a_long = ((long) get_x(t, "position") << 16) | get_y(t, "position");
        }
        te = (timer_element *) alloc(sizeof *te);
        (void) memset(te, 0, sizeof *te);
        te->tid = (unsigned long) id_number(json_member(r, "id"));
        te->timeout = get_long(r, "deadline");
        te->kind = kind;
        te->func_index = key_index(LSK_TIMER_ACTION, get_str(r, "action"));
        te->arg = arg;
        *tail = te, tail = &te->next;
        taken[i] = TRUE;
    }
}

/* ---- the global entities ----------------------------------------------------- */

/* where a migrating object is bound (livesnap.c put_object_placement) */
static void
read_migration(struct obj *o, struct jv *p)
{
    struct jv *t = json_member(p, "migrationTraits");
    d_level to, from;
    long mask;
    int i;

    level_of(json_member(p, "destination"), &to);
    level_of(json_member(p, "migrationOrigin"), &from);
    o->ox = to.dnum, o->oy = to.dlevel;
    o->omigr_from_dnum = from.dnum, o->omigr_from_dlevel = from.dlevel;
    mask = key_index(LSK_MIGR_ARRIVAL, get_str(p, "arrival"));
    if (mask < 0)
        mask = 0;
    if (get_bool(p, "doNotBreak")) mask |= MIGR_NOBREAK;
    if (get_bool(p, "doNotScatter")) mask |= MIGR_NOSCATTER;
    if (get_bool(p, "toSpecies")) mask |= MIGR_TO_SPECIES;
    if (get_bool(p, "leftovers")) mask |= MIGR_LEFTOVERS;
    o->owornmask = mask;
    if (mask & MIGR_TO_SPECIES) {
        o->corpsenm = 0;
        for (i = 0; i < jlen(t); i++)
            o->corpsenm |= (int) key_value(LSK_MIGR_TRAIT, jstr(json_element(t, i)), 0);
    }
}

static void
read_global_entities(struct jv *g)
{
    struct jv *ents = json_member(g, "entities"), *ord = json_member(g, "ordering"),
              *objs = json_member(ents, "objects");
    struct monst *m, **mtail = &gm.migrating_mons;
    struct obj *o;
    int i;

    read_objects(objs);
    read_monsters(json_member(ents, "monsters"));
    gi.invent = chain_objects(json_member(json_member(g, "hero"), "inventory"), OBJ_INVENT,
                              (struct monst *) 0, (struct obj *) 0);
    gm.migrating_objs = chain_objects(json_member(ord, "migratingObjects"), OBJ_MIGRATING,
                                      (struct monst *) 0, (struct obj *) 0);
    for (o = gm.migrating_objs; o; o = o->nobj)
        read_migration(o, json_member(entry(objs, "object", o->o_id), "placement"));
    for (i = 0; i < jlen(json_member(ord, "migratingMonsters")); i++) {
        if (!(m = MON_BY_ID(id_number(json_element(json_member(ord, "migratingMonsters"), i)))))
            continue;
        m->nmon = 0;
        *mtail = m, mtail = &m->nmon;
    }
}

/* ---- the bundle ------------------------------------------------------------- */

extern void livesnap_capture_level(long);           /* livesnap.c */
extern void livesnap_shift_pet_times(long);         /* livesnap.c */
extern void livesnap_quest_text_load(void);                  /* questpgr.c */
extern void livesnap_show_message(const char *, boolean);   /* topl.c */
extern void ext_restore_reflections(void);              /* ext.c */

static struct jv rec;     /* the session record */
static char *rec_text;    /* its text, which rec's spans point into */

/* "YYYY-MM-DDThh:mm:ssZ" as a time_t (UTC) */
static time_t
utc_time(const char *s)
{
    int y, mo, d, h, mi, se;
    long days;

    if (!s || sscanf(s, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &se) != 6)
        return 0;
    /* days from 1970-01-01 (proleptic Gregorian) */
    y -= mo <= 2;
    days = 365L * y + y / 4 - y / 100 + y / 400
           + (153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1 - 719468L;
    return (time_t) (days * 86400L + h * 3600L + mi * 60L + se);
}

/* the ledger of the level whose shopkeeper bills a shop-bill object */
static int
bill_level(struct jv *g, long oid)
{
    struct jv *p = json_member(entry(json_member(json_member(g, "entities"), "objects"), "object", oid),
                     "placement");
    const char *ref = jstr(json_member(json_member(p, "shopkeeper"), "$ref"));

    return (ref && !strncmp(ref, "level:", 6)) ? atoi(ref + 6) : 0;
}

/* 10.2: the bill objects a level keeps, in their batch's order */
static struct obj *
level_bills(struct jv *g, int ledger)
{
    struct jv *ids = json_member(json_member(g, "ordering"), "billObjects");
    struct obj *head = 0, **tail = &head, *o;
    int i;

    for (i = 0; i < jlen(ids); i++) {
        long oid = id_number(json_element(ids, i));

        if (bill_level(g, oid) != ledger || !(o = OBJ_BY_ID(oid)))
            continue;
        o->where = OBJ_ONBILL;
        o->nobj = 0;
        *tail = o, tail = &o->nobj;
    }
    return head;
}

/* a level's bill objects went into its file with it: forget them here */
static void
forget_bills(struct jv *g, int ledger)
{
    int i;

    for (i = 0; i < nobjs; i++)
        if (bill_level(g, objmap[i].id) == ledger)
            objmap[i].id = 0, objmap[i].p = 0;
}

/* The light list in the global ordering's live batch (FIELDS.md 10.2): the
   global lights and the current level's, each made by its own part. */
static void
order_lights(struct jv *refs)
{
    light_source *head = 0, **tail = &head, **pp, *ls;
    int i;

    for (i = 0; i < jlen(refs); i++) {
        const char *ref = jstr(json_member(json_element(refs, i), "$ref")), *id;

        if (!ref || !(id = strrchr(ref, '/')))
            continue;
        id++;
        for (pp = &gl.light_base; (ls = *pp) != 0; pp = &ls->next) {
            char b[64];

            if (ls->type == LS_OBJECT)
                Sprintf(b, "light:object:%u", ((struct obj *) ls->id.a_obj)->o_id);
            else if (ls->id.a_monst == &gy.youmonst)
                Strcpy(b, "light:hero");
            else
                Sprintf(b, "light:monster:%u", ((struct monst *) ls->id.a_monst)->m_id);
            if (!strcmp(b, id))
                break;
        }
        if (!ls)
            continue;
        *pp = ls->next;
        ls->next = 0;
        *tail = ls, tail = &ls->next;
    }
    *tail = gl.light_base;
    gl.light_base = head;
}

/* Timers in the scheduler's queue order (the levels' were taken out with
   their level files as they were written). */
static void
order_timers(struct jv *queue)
{
    timer_element *head = 0, **tail = &head, **pp, *t;
    int i;

    for (i = 0; i < jlen(queue); i++) {
        long id = id_number(json_element(queue, i));

        for (pp = &gt.timer_base; *pp; pp = &(*pp)->next)
            if ((long) (*pp)->tid == id)
                break;
        if (!(t = *pp))
            continue;
        *pp = t->next;
        t->next = 0;
        *tail = t, tail = &t->next;
    }
    *tail = gt.timer_base;
    gt.timer_base = head;
}

static boolean pending;    /* a record waits to be resumed */

/* sys/unix/unixmain.c, before the hero is named: whether a record waits to
   be resumed; if so, it names the hero (no name prompt; the lock file goes
   by the name) */
boolean
livesnap_import_begin(void)
{
    FILE *f = fopen(IMPORT_PATH, "r");
    long n;

    if (!f)
        return FALSE;
    pending = TRUE;
    (void) fseek(f, 0L, SEEK_END);
    n = ftell(f);
    (void) fseek(f, 0L, SEEK_SET);
    rec_text = (char *) alloc((unsigned) n + 1);
    n = (long) fread(rec_text, 1, (size_t) n, f);
    rec_text[n] = 0;
    (void) fclose(f);
    (void) remove(IMPORT_PATH);
    jp = rec_text;
    jparse(&rec);
    read_player(json_member(json_member(json_member(json_member(&rec, "game"), "parts"), "global"), "player"));
    return TRUE;
}

boolean
livesnap_pending(void)
{
    return pending;
}

/* Rebuild the game of the record (see the top of this file). */
void
livesnap_import(void)
{
    struct jv *game = json_member(&rec, "game"), *parts = json_member(game, "parts"),
              *man = json_member(game, "manifest"), *g = json_member(parts, "global"),
              *levels = json_member(man, "levels"),
              *timers = json_member(json_member(g, "entities"), "timers"),
              *queue = json_member(json_member(g, "scheduler"), "timerQueue"),
              *pres = json_member(parts, "presentation"), *cur, *mw;
    const char *curid = get_str(man, "currentLevel");
    int movement, felt;
    boolean *taken = (boolean *) alloc((unsigned) (jlen(queue) + 1));
    char whynot[BUFSZ];
    d_level here;
    int i;

    (void) memset(taken, 0, (size_t) jlen(queue) + 1);
    program_state.restoring = REST_GSTATE;

    /* 1. newgame()'s static set-up; the record overrides its shuffles */
    notice_mon_off();
    svc.context.tribute.tributesz = sizeof (struct tribute_info);
    for (i = LOW_PM; i < NUMMONS; i++)
        svm.mvitals[i].mvflags = mons[i].geno & G_NOCORPSE;
    init_objects();
    ext_load_modules();
    read_character(json_member(g, "player"), json_member(g, "gameplayFlags"));
    role_init();
    init_dungeons();
    init_artifacts();
    u_init_misc();
    read_player(json_member(g, "player"));
    l_nhcore_init();
    reset_glyphmap(gm_newgame);

    /* 2. the global part */
    read_identity(json_member(g, "identity"));
    svm.moves = get_long(json_member(g, "time"), "moves");
    ubirthday = utc_time(get_str(json_member(g, "time"), "birthDatetime"));
    urealtime.realtime = get_long(json_member(g, "time"), "realTimeSeconds");
    urealtime.start_timing = getnow(); /* as restgamestate() does */
    read_gameplay_flags(json_member(g, "gameplayFlags"));
    read_dungeon_state(json_member(g, "dungeon"));
    read_generated_levels(json_member(json_member(g, "dungeon"), "generatedLevels"));
    read_knowledge(json_member(g, "knowledge"), json_member(g, "staticOverlays"));
    read_fruits(json_member(json_member(g, "staticOverlays"), "fruits"));
    read_progress(json_member(g, "progress"));
    read_hero(json_member(g, "hero"));
    /* as restore.c: the base form first (set_uasmon() copies it to
       u.mcham), and the movement left as saved (set_mon_data() would
       prorate it from the role's form to a slower one) */
    gy.youmonst.cham = u.mcham;
    movement = u.umovement;
    set_uasmon();
    u.umovement = movement;
    read_global_entities(g);
    read_history(json_member(g, "history"));
    iflags.undo = get_bool(json_member(&rec, "settings"), "historyEnabled");
    if (get_bool(json_member(json_member(g, "scriptState"), "data"), "questTextLoaded"))
        livesnap_quest_text_load();
    here = u.uz;

    /* 3. the other levels, each built and written to its level file */
    program_state.restoring = REST_LEVELS;
    for (i = 0; i < jlen(levels); i++) {
        struct jv *ref = json_element(levels, i), *L;
        const char *id = get_str(ref, "levelId");
        int ledger = (int) id_number(json_member(ref, "levelId")), mark = nobjs,
            mmark = nmons;
        NHFILE *nhfp;

        if (!id || (curid && !strcmp(id, curid)) || ledger <= 0
            || ledger >= MAXLINFO)
            continue;
        L = json_member(parts, id);
        level_of(json_member(ref, "levelId"), &u.uz);
        read_level(L);
        read_map_descriptions(json_member(L, "extensions"));
        read_timers(timers, queue, taken, id);
        gb.billobjs = level_bills(g, ledger);
        svo.omoves = get_long(L, "lastActiveMove");
        livesnap_capture_level(svo.omoves); /* as a restore keeps it */
        /* as the move the level was left at, once savelev makes them
           relative to this one */
        livesnap_shift_pet_times(svm.moves - svo.omoves);
        if (!(nhfp = create_levelfile(ledger, whynot)))
            panic("livesnap import: %s", whynot);
        nhfp->mode = WRITING | FREEING;
        savelev(nhfp, (xint8) ledger);
        close_nhfile(nhfp);
        svl.level_info[ledger].flags |= LFILE_EXISTS;
        nobjs = mark, nmons = mmark; /* freed with the level */
        forget_bills(g, ledger);
    }

    /* 4. the current level, then dorecover()'s closing steps */
    program_state.restoring = REST_CURRENT_LEVEL;
    u.uz = here;
    cur = json_member(parts, curid ? curid : "");
    read_level(cur);
    read_map_descriptions(json_member(cur, "extensions"));
    gb.billobjs = level_bills(g, ledger_no(&u.uz));
    read_timers(timers, queue, taken, curid);
    order_timers(queue);
    read_light_sources(json_member(json_member(g, "entities"), "lightSources"),
                       json_member(json_member(g, "ordering"), "lightSources"));
    order_lights(json_member(json_member(g, "ordering"), "lightSources"));
    link_hero(json_member(g, "hero"));
    if (u.usteed && svl.level.monsters[u.usteed->mx][u.usteed->my] == u.usteed)
        svl.level.monsters[u.usteed->mx][u.usteed->my] = 0;
    read_command_context(json_member(g, "commandContext"));
    free(taken);
    ext_restore_reflections();

    keep_memory(FALSE);
    felt = u.bc_felt; /* newsym() on the hero's square feels the ball */
    if (Is_rogue_level(&u.uz))
        assign_graphics(ROGUESET);
    reset_glyphmap(gm_levelchange);
    max_rank_sz();
    reglyph_darkroom();
    vision_reset();
    gv.vision_full_recalc = 1;
    vision_recalc(0);
    program_state.restoring = 0;
    program_state.something_worth_saving = 1;
    program_state.beyond_savefile_load = 1;
    notice_mon_on();
    docrt();
    keep_memory(TRUE);
    u.bc_felt = felt;
    read_drawn_glyphs(json_member(pres, "drawnGlyphs"));
    disp.botlx = TRUE;
    bot();
    read_status_time(json_member(pres, "statusTimeShown"));
    mw = json_member(pres, "messageWindow");
    livesnap_show_message(jstr(json_element(json_member(mw, "currentMessages"), 0)),
                     get_bool(mw, "requiresAcknowledgement"));
    curs_on_u();

    /* 5. the PRNG states, last: nothing above counts */
    read_rng_stream(json_member(json_member(g, "rng"), "core"), livesnap_rng_context(0));
    read_rng_stream(json_member(json_member(g, "rng"), "display"), livesnap_rng_context(1));
}
