/* livesnap-import.c — resume a game from a Livesnap record
 * (phase2/state/FIELDS.md).
 *
 * The mirror of wasm/livesnap.c: each read_* function here takes back what
 * the put_* function of the same name there writes.  A resumed game starts
 * like a restored one (sys/unix/unixmain.c): instead of reading a save
 * file, ext_livesnap_import() rebuilds NetHack's structures from the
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

extern void ext_set_worm(struct monst *, const coord *, int, long); /* worm.c */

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
J(struct jv *o, const char *k)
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
JA(struct jv *a, int i)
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

#define GI(o, k) ((int) jnum(J((o), (k))))
#define GL(o, k) ((long) jnum(J((o), (k))))
#define GB(o, k) (jnum(J((o), (k))) != 0)
#define GS(o, k) jstr(J((o), (k)))
#define GX(o, k) ((coordxy) jnum(JA(J((o), (k)), 0)))
#define GY(o, k) ((coordxy) jnum(JA(J((o), (k)), 1)))

/* a hexadecimal u64 word ("u64-lower-hex-16") */
static unsigned long long
jhex(struct jv *v)
{
    return v->t == 's' ? strtoull(v->s, (char **) 0, 16) : 0ULL;
}

/* "<prefix>:<n>" and "...#/entities/<kind>/<prefix>:<n>" references: n */
static long
jid(struct jv *v)
{
    const char *s = jstr(v), *c;

    if (v->t == 'o')
        s = jstr(J(v, "$ref"));
    if (!s || !(c = strrchr(s, ':')))
        return 0;
    return strtol(c + 1, (char **) 0, 10);
}

/* ---- ruleset keys back to C values --------------------------------------- */

static int
lsk(const char *const *t, int n, const char *k)
{
    int i;

    if (k)
        for (i = 0; i < n; i++)
            if (t[i] && !strcmp(t[i], k))
                return i;
    return -1;
}

static long
lskv(const struct ls_valkey *t, const char *k, long dflt)
{
    if (k)
        for (; t->key; t++)
            if (!strcmp(t->key, k))
                return t->value;
    return dflt;
}

#define KEYIX(table, k) lsk(table, table##_N, (k))

extern int ext_object_by_id(const char *), ext_monster_by_id(const char *);
extern int ext_artifact_by_key(const char *), ext_like_otyp(int);

static int
otyp_of(const char *k)
{
    if (k && !strncmp(k, "mod:", 4))
        return ext_object_by_id(k + 4);
    return KEYIX(LSK_OBJECT, k);
}

static int
mndx_of(const char *k)
{
    if (!k)
        return NON_PM;
    if (!strncmp(k, "mod:", 4))
        return ext_monster_by_id(k + 4);
    return KEYIX(LSK_MONSTER, k);
}

static int
artifact_of(const char *k)
{
    if (!k)
        return 0;
    if (!strncmp(k, "mod:", 4))
        return ext_artifact_by_key(k + 4);
    return KEYIX(LSK_ARTIFACT, k);
}

static aligntyp
align_of(const char *k)
{
    return (aligntyp) lskv(LSK_ALIGNMENT, k, A_NONE);
}

/* a level reference (level:<ledger>, or an address with levelId) */
static void
level_of(struct jv *v, d_level *lev)
{
    long l = jid(v->t == 'o' && J(v, "levelId")->t ? J(v, "levelId") : v);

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
    int t = KEYIX(LSK_TERRAIN, jstr(f("terrain", arg)));
    int flags = (int) jnum(f("terrainTransitionResidue", arg));
#define FB(k) (jnum(f((k), arg)) != 0)

    if (t < 0)
        t = STONE;
    *horizontal = orient && !strcmp(orient, "horizontal");
    if (IS_WALL(t) || t == DBWALL) {
        flags |= (int) jnum(f("wallMode", arg)) & WM_MASK;
        if (FB("wallNonDiggable")) flags |= W_NONDIGGABLE;
        if (FB("wallNonPassable")) flags |= W_NONPASSWALL;
    } else if (t == SDOOR) {
        flags |= (int) jnum(f("wallMode", arg)) & WM_MASK;
        if ((s = jstr(f("doorState", arg))) && !strcmp(s, "locked"))
            flags |= D_LOCKED;
        if (FB("doorTrapped")) flags |= D_TRAPPED;
    } else if (t == DOOR) {
        s = jstr(f("doorState", arg));
        flags |= !s || !strcmp(s, "doorway") ? D_NODOOR
                 : !strcmp(s, "broken") ? D_BROKEN
                 : !strcmp(s, "open") ? D_ISOPEN
                 : !strcmp(s, "locked") ? D_LOCKED : D_CLOSED;
        if (FB("doorTrapped")) flags |= D_TRAPPED;
    } else if (t == DRAWBRIDGE_UP || t == DRAWBRIDGE_DOWN) {
        int d = KEYIX(LSK_DB_DIR, jstr(f("drawbridgeDirection", arg)));

        flags |= (d < 0 ? 0 : d) & DB_DIR;
        flags |= (int) lskv(LSK_DB_SUBSTRATE,
                            jstr(f("drawbridgeSubstrate", arg)), 0);
    } else if (t == ALTAR) {
        flags |= Align2amask(align_of(jstr(f("altarAlignment", arg))));
        if (FB("altarShrine")) flags |= AM_SHRINE;
        if (FB("altarSanctum")) flags |= AM_SANCTUM;
    } else if (t == STONE || t == IRONBARS) {
        if (FB("wallNonDiggable")) flags |= W_NONDIGGABLE;
        if (FB("wallNonPassable")) flags |= W_NONPASSWALL;
    } else if (t == TREE) {
        if (FB("treeLooted")) flags |= TREE_LOOTED;
        if (FB("treeSwarmReleased")) flags |= TREE_SWARM;
        if (FB("wallNonDiggable")) flags |= W_NONDIGGABLE;
        if (FB("wallNonPassable")) flags |= W_NONPASSWALL;
    } else if (t == SINK) {
        if (FB("sinkLootedPudding")) flags |= S_LPUDDING;
        if (FB("sinkLootedDishwasher")) flags |= S_LDWASHER;
        if (FB("sinkLootedRing")) flags |= S_LRING;
    } else if (t == FOUNTAIN) {
        if (FB("fountainLooted")) flags |= F_LOOTED;
        if (FB("fountainWarned")) flags |= F_WARNED;
        *horizontal = FB("fountainBlessed");
    } else if (t == LADDER) {
        flags |= (int) lskv(LSK_LADDER, jstr(f("ladderDirection", arg)), 0);
    } else if (t == ICE) {
        flags |= (int) lskv(LSK_ICE, jstr(f("iceOrigin", arg)), 0);
    } else if (t == THRONE) {
        if (FB("throneLooted")) flags |= T_LOOTED;
    } else if (t == GRAVE) {
        if (FB("graveEmpty")) flags |= 1;
        *horizontal = FB("graveDisturbed");
    }
#undef FB
    *typ = (schar) t, *fl = flags;
}

static struct jv *
member_of(const char *k, void *o)
{
    return J((struct jv *) o, k);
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
    struct jv *c = J(r, "condition"), *x = J(r, "extra"),
              *um = J(r, "unmodeledState"), *carrier;
    int otyp = otyp_of(GS(r, "type")), like, kind, spe = 0;
    const char *s, *let;
    static const char *const losses[] = { "none", "other", "dropped",
                                          "stolen", "destroyed" };

    *o = cg.zeroobj;
    if (otyp < 0)
        otyp = STRANGE_OBJECT;
    like = otyp < NUM_OBJECTS ? otyp : ext_like_otyp(otyp);
    o->o_id = (unsigned) jid(J(r, "id"));
    o->otyp = otyp;
    o->oclass = objects[otyp].oc_class;
    o->where = OBJ_FREE;
    /* as mksobj leaves it: NON_PM, but 0 where the field is a flag */
    o->corpsenm = (otyp == LOADSTONE || otyp == BOULDER) ? 0 : NON_PM;
    o->quan = GL(r, "quantity");
    o->owt = GI(r, "weight");
    let = GS(r, "inventoryLetter");
    o->invlet = let ? *let : 0;
    o->oartifact = artifact_of(GS(r, "artifact"));
    o->age = GL(r, "age");
    o->owornmask = GL(r, "wornMask");
    o->oeaten = GI(r, "nutritionRemaining");
    o->timed = GI(r, "timersAttached");
    o->oeroded = GI(c, "primaryDamage");
    o->oeroded2 = GI(c, "secondaryDamage");
    o->oerodeproof = GB(c, "damageProof");
    o->recharged = GI(c, "rechargeCount");
    if (GB(c, "onIce") && !o->recharged)
        o->recharged = 1;
    o->olocked = GB(c, "locked") || GB(um, "olocked");
    o->obroken = GB(c, "broken") || GB(um, "obroken");
    o->otrapped = GB(c, "hazardActive") || GB(um, "otrapped");
    o->blessed = GB(r, "blessed");
    o->cursed = GB(r, "cursed");
    o->known = GB(r, "knownExact");
    o->dknown = GB(r, "knownDescription");
    o->bknown = GB(r, "knownBuc");
    o->rknown = GB(r, "knownErosionProof");
    o->cknown = GB(r, "knownContents");
    o->lknown = GB(r, "knownLock");
    o->tknown = GB(r, "knownTrap");
    o->unpaid = GB(r, "unpaid");
    o->no_charge = GB(r, "noCharge");
    o->lamplit = GB(r, "lit");
    o->greased = GB(r, "greased");
    o->globby = GB(r, "globby");
    o->pickup_prev = GB(r, "pickedUpPreviously");
    o->ghostly = GB(r, "ghostly");
    o->how_lost = (s = GS(r, "lossReason")) ? lsk(losses, SIZE(losses), s) : 0;
    if (o->how_lost > 4)
        o->how_lost = 0;
    o->bypass = GB(um, "bypass");
    if (!GI(r, "studyCount"))
        o->usecount = GI(um, "usecount");

    /* the type-selected fields (livesnap.c put_object_state) */
    kind = LSK_OBJDEF[like].state;
    switch (kind) {
    case LSK_SK_ENCHANTMENT:
        spe = GI(r, "enchantment");
        break;
    case LSK_SK_CHARGES:
        spe = GI(r, "charges");
        break;
    case LSK_SK_CORPSE:
    case LSK_SK_FIGURINE:
    case LSK_SK_STATUE:
        o->corpsenm = mndx_of(GS(r, "species"));
        s = GS(r, "gender");
        spe = !s ? 0 : !strcmp(s, "male") ? CORPSTAT_MALE
              : !strcmp(s, "female") ? CORPSTAT_FEMALE
              : !strcmp(s, "neuter") ? CORPSTAT_NEUTER : 0;
        if (kind == LSK_SK_STATUE && GB(r, "historic"))
            spe |= CORPSTAT_HISTORIC;
        break;
    case LSK_SK_EGG:
        o->corpsenm = mndx_of(GS(r, "species"));
        spe = GB(r, "laidByHero") ? 1 : GB(r, "royalJellyUpgraded") ? 2 : 0;
        break;
    case LSK_SK_TIN:
        o->corpsenm = mndx_of(GS(r, "species"));
        s = GS(r, "tinContents");
        if (s && !strcmp(s, "spinach")) {
            spe = 1;
        } else {
            int prep = KEYIX(LSK_TIN_PREP, GS(r, "preparation"));

            spe = prep >= 0 ? -(prep + 1) : 0;
        }
        break;
    case LSK_SK_FRUIT:
        spe = (int) jid(J(r, "fruit"));
        break;
    case LSK_SK_CANDY_WRAPPER:
        spe = KEYIX(LSK_CANDY, GS(r, "wrapper"));
        if (spe < 0)
            spe = 0;
        break;
    case LSK_SK_TOWEL:
        spe = GI(r, "wetness");
        break;
    case LSK_SK_CANDELABRUM:
        spe = GI(r, "attachedCandles");
        break;
    case LSK_SK_MAGIC_LAMP:
        spe = GB(r, "djinniPresent");
        break;
    case LSK_SK_SPECIAL_CONTAINER:
        s = GS(r, "specialContents");
        spe = !s ? 0 : !strcmp(s, "Schrodinger's cat") ? 1
              : !strcmp(s, "royal coffers") ? 2 : 0;
        break;
    case LSK_SK_LEASH:
        o->leashmon = (unsigned) jid(J(r, "leashedMonster"));
        break;
    case LSK_SK_POTION_ORIGIN:
        o->fromsink = GB(r, "fromSink");
        break;
    case LSK_SK_SPELLBOOK_STUDY:
    case LSK_SK_NOVEL:
        if (kind == LSK_SK_NOVEL)
            o->novelidx = GI(r, "novelIndex");
        o->spestudied = GI(r, "studyCount");
        break;
    case LSK_SK_SCARE_MONSTER_SCROLL:
        s = GS(r, "pickupState");
        spe = s && !strcmp(s, "picked up");
        break;
    case LSK_SK_MAIL_SCROLL:
        s = GS(r, "provenance");
        spe = !s ? 0 : !strcmp(s, "bones or wish") ? 1
              : !strcmp(s, "written") ? 2 : 0;
        break;
    case LSK_SK_VENOM:
        spe = GB(r, "createdByHero");
        break;
    case LSK_SK_LIGHT_ORIGIN:
        spe = !GB(r, "transformedFromSpecialLight");
        break;
    case LSK_SK_STACK_VARIANT:
        spe = GI(r, "stackVariant");
        break;
    default:
        break;
    }
    if (J(um, "spe")->t == 'n') /* outside the typed field's range */
        spe = GI(um, "spe");
    o->spe = spe;
    if (J(um, "corpsenm")->t == 'n')
        o->corpsenm = GI(um, "corpsenm");
    carrier = J(J(J(r, "extensions"), "org.nethack.saddle-carrier-history"),
                "formerCarrier");
    if (otyp == SADDLE && carrier->t == 's')
        o->corpsenm = (int) jid(carrier); /* the m_id of its last steed */

    /* the attached extras */
    if ((s = GS(x, "givenName")) != 0)
        new_oname(o, (int) strlen(s) + 1), Strcpy(ONAME(o), s);
    if (J(x, "associatedIdentity")->t == 's') {
        newomid(o);
        OMID(o) = (unsigned) jid(J(x, "associatedIdentity"));
    } else if (J(x, "billingWeight")->t == 'n') {
        newomid(o);
        OMID(o) = (unsigned) GI(x, "billingWeight");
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
    struct jv *m = J(J(r, "extra"), "attachedMonster");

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
    const char *kind = GS(a, "kind"), *v = GS(a, "value");

    *corpsenm = NON_PM;
    if (!kind || !strcmp(kind, "self")) {
        *ap_type = M_AP_NOTHING, *appearance = 0;
    } else if (!strcmp(kind, "map feature")) {
        *ap_type = M_AP_FURNITURE;
        *appearance = (unsigned) KEYIX(LSK_MAPSYM, v);
        if (*appearance == S_altar)
            *corpsenm = Align2amask(align_of(GS(a, "altarAlignment")));
    } else if (!strcmp(kind, "object")) {
        *ap_type = M_AP_OBJECT;
        *appearance = (unsigned) otyp_of(v);
        if (J(a, "objectSpecies")->t == 's')
            *corpsenm = mndx_of(GS(a, "objectSpecies"));
        else if (J(a, "fruit")->t == 's')
            *corpsenm = (int) jid(J(a, "fruit"));
    } else if (!strcmp(kind, "monster")) {
        *ap_type = M_AP_MONSTER, *appearance = (unsigned) mndx_of(v);
    }
}

static int
room_slot(struct jv *v)
{
    return (int) jid(v);
}

static void
read_monster_extra(struct monst *m, struct jv *x)
{
    struct jv *e;
    const char *s;
    int i;

    if ((s = GS(x, "givenName")) != 0)
        new_mgivenname(m, (int) strlen(s) + 1), Strcpy(MGIVENNAME(m), s);
    if ((e = J(x, "pet"))->t == 'o') {
        struct edog *d;

        newedog(m);
        d = EDOG(m);
        d->droptime = GL(e, "lastDropMove");
        d->dropdist = GI(e, "lastDropDistance");
        d->apport = GI(e, "apport");
        d->whistletime = GL(e, "lastWhistleMove");
        d->hungrytime = GL(e, "hungryAtMove");
        d->ogoal.x = GX(e, "previousGoal"), d->ogoal.y = GY(e, "previousGoal");
        d->abuse = GI(e, "abuse");
        d->revivals = GI(e, "revivals");
        d->mhpmax_penalty = GI(e, "maximumHpPenalty");
        d->killed_by_u = GB(e, "heroTriedToKill");
    }
    if ((e = J(x, "minion"))->t == 'o') {
        newemin(m);
        EMIN(m)->min_align = align_of(GS(e, "alignment"));
        EMIN(m)->renegade = GB(e, "renegade");
    }
    if ((e = J(x, "priest"))->t == 'o') {
        struct epri *p;

        newepri(m);
        p = EPRI(m);
        p->shralign = align_of(GS(e, "shrineAlignment"));
        p->shroom = (schar) (room_slot(J(e, "shrineRoom")) + ROOMOFFSET);
        p->shrpos.x = GX(e, "shrinePosition");
        p->shrpos.y = GY(e, "shrinePosition");
        level_of(J(e, "shrineLevel"), &p->shrlevel);
        p->cheapskate_count = GI(e, "cheapskateCount");
        p->intone_time = GL(e, "lastIntoneMove");
        p->enter_time = GL(e, "lastEnterMove");
        p->hostile_time = GL(e, "lastHostileMove");
        p->peaceful_time = GL(e, "lastPeacefulMove");
    }
    if ((e = J(x, "shopkeeper"))->t == 'o') {
        struct eshk *k;
        struct jv *bill = J(e, "bill");

        neweshk(m);
        k = ESHK(m);
        k->robbed = GL(e, "robbed");
        k->credit = GL(e, "credit");
        k->debit = GL(e, "debit");
        k->loan = GL(e, "loan");
        k->shoptype = KEYIX(LSK_ROOMTYPE, GS(e, "shopType"));
        k->shoproom = (schar) (room_slot(J(e, "shopRoom")) + ROOMOFFSET);
        k->following = GB(e, "following");
        k->surcharge = GB(e, "surcharge");
        k->dismiss_kops = GB(e, "dismissKops");
        k->shk.x = GX(e, "homePosition"), k->shk.y = GY(e, "homePosition");
        k->shd.x = GX(e, "doorPosition"), k->shd.y = GY(e, "doorPosition");
        level_of(J(e, "shopLevel"), &k->shoplevel);
        k->billct = 0;
        for (i = 0; i < jlen(bill) && i < BILLSZ; i++) {
            struct jv *b = JA(bill, i);

            k->bill[i].bo_id = (unsigned) jid(J(b, "objectId"));
            k->bill[i].useup = GB(b, "usedUp");
            k->bill[i].price = GL(b, "unitPrice");
            k->bill[i].bquan = GL(b, "usedQuantity");
            k->billct++;
        }
        k->bill_p = GB(e, "occupancyRecheckPending")
                        ? (struct bill_x *) -1000 : &k->bill[0];
        k->break_seq = GL(e, "breakSequence");
        k->seq_peaceful = GB(e, "sequenceWasPeaceful");
        k->visitct = GI(e, "visitCount");
        Strcpy(k->customer, (s = GS(e, "customerName")) ? s : "");
        Strcpy(k->shknam, (s = GS(e, "shopkeeperName")) ? s : "");
    }
    if ((e = J(x, "vaultGuard"))->t == 'o') {
        struct egd *g;
        struct jv *fc = J(e, "fakeCorridor");

        newegd(m);
        g = EGD(m);
        g->fcbeg = GI(e, "restoreCursor");
        g->fcend = GI(e, "constructedLength");
        g->vroom = room_slot(J(e, "vaultRoom"));
        g->gdx = GX(e, "goal"), g->gdy = GY(e, "goal");
        g->ogx = GX(e, "previousPosition"), g->ogy = GY(e, "previousPosition");
        level_of(J(e, "homeLevel"), &g->gdlevel);
        g->warncnt = GI(e, "warningCount");
        g->dropgoldcnt = GI(e, "dropGoldDemandCount");
        g->gddone = GB(e, "released");
        g->witness = GI(e, "witnessFlags");
        for (i = 0; i < jlen(fc) && i < FCSIZ; i++) {
            struct jv *f = JA(fc, i);
            int fl;

            g->fakecorr[i].fx = GX(f, "position");
            g->fakecorr[i].fy = GY(f, "position");
            read_terrain_flag_state(J(f, "state"), &g->fakecorr[i].ftyp, &fl);
            g->fakecorr[i].flags = fl;
        }
    }
    if ((e = J(x, "bones"))->t == 'o') {
        struct ebones *b;

        newebones(m);
        b = EBONES(m);
        b->role = KEYIX(LSK_ROLE, GS(e, "role"));
        b->race = KEYIX(LSK_RACE, GS(e, "race"));
        b->oldalign.type = align_of(GS(J(e, "oldAlignment"), "type"));
        b->oldalign.record = GI(J(e, "oldAlignment"), "record");
        b->oldalign.abuse = GI(J(e, "oldAlignment"), "abuse");
        b->deathlevel = GI(e, "experienceLevelAtDeath");
        b->luck = GI(e, "luck");
        b->mnum = mndx_of(GS(e, "species"));
        b->female = GB(e, "female");
        b->demigod = GB(e, "demigod");
        b->crowned = GB(e, "crowned");
    }
}

/* A monster from its record, not yet anywhere (its inventory, weapon and
   place come later); a nested one (a corpse's) is kept out of the map. */
static struct monst *
read_monster(struct jv *r, boolean nested)
{
    struct monst *m = newmonst();
    struct jv *st = J(r, "statuses"), *ts = J(r, "transitState"),
              *trk = J(r, "track"), *w = J(r, "wormState");
    const char *pl = GS(r, "placement"), *s;
    int mndx = mndx_of(GS(r, "species")), i, corpsenm;
    uchar ap_type;
    unsigned appearance;

    *m = cg.zeromonst;
    if (mndx < LOW_PM)
        mndx = PM_GIANT_ANT;
    m->m_id = (unsigned) jid(J(r, "id"));
    m->data = &mons[mndx];
    m->mnum = mndx;
    m->cham = (J(r, "originalShapechangerSpecies")->t == 's')
                  ? mndx_of(GS(r, "originalShapechangerSpecies")) : NON_PM;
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
    if (GB(ts, "bubbleMoving")) m->mstate |= MON_BUBBLEMOVE;
    if (GB(ts, "endgameFree")) m->mstate |= MON_ENDGAME_FREE;
    if (GB(ts, "endgameMigrating")) m->mstate |= MON_ENDGAME_MIGR;
    if (GB(ts, "obliterate")) m->mstate |= MON_OBLITERATE;
    if (GB(ts, "stillArriving")) m->mstate |= MON_STILL_ARRIVING;
    m->mstate |= GL(J(r, "unmodeledState"), "mstate");
    if (J(r, "position")->t == 'a')
        m->mx = GX(r, "position"), m->my = GY(r, "position");
    m->mux = GX(r, "believedHeroPosition");
    m->muy = GY(r, "believedHeroPosition");
    for (i = 0; i < MTSZ && i < jlen(trk); i++) {
        m->mtrack[i].x = (coordxy) jnum(JA(JA(trk, i), 0));
        m->mtrack[i].y = (coordxy) jnum(JA(JA(trk, i), 1));
    }
    m->mgoal.x = GX(r, "goal"), m->mgoal.y = GY(r, "goal");
    m->mhp = GI(r, "hitPoints");
    m->mhpmax = GI(r, "maximumHitPoints");
    m->m_lev = GI(r, "level");
    m->malign = GI(r, "alignmentValue");
    m->movement = GI(r, "movement");
    m->mspeed = speed_of(GS(r, "speed"));
    m->permspeed = speed_of(GS(r, "intrinsicSpeed"));
    m->mlstmv = GL(r, "lastMove");
    m->mspec_used = GI(r, "specialCooldown");
    m->meating = GI(r, "eatingTurns");
    m->mtame = GI(r, "tameness");
    m->mfleetim = GI(r, "fleeTurns");
    m->mblinded = GI(r, "blindTurns");
    m->mfrozen = GI(r, "frozenTurns");
    m->mstrategy = (unsigned long) jnum(J(r, "strategy"));
    m->mtrapseen = GL(r, "trapKnowledge");
    if (m->mstate & MON_MIGRATING) {
        d_level to;
        struct jv *a = J(r, "originLevel");

        level_of(J(r, "destinationLevel"), &to);
        m->mux = to.dnum, m->muy = to.dlevel;
        m->mtrack[0].x = KEYIX(LSK_MIGR_ARRIVAL, GS(r, "arrivalMode"));
        m->mtrack[0].y = (GB(r, "arrivingFromDeeperLevel") ? 1 : 0)
                         | (GB(r, "originWasWizardTower") ? 2 : 0);
        m->mtrack[1].x = GX(r, "preferredPosition");
        m->mtrack[1].y = GY(r, "preferredPosition");
        m->mtrack[2].x = ledger_to_dnum((xint16) GI(a, "ledger"));
        m->mtrack[2].y = ledger_to_dlev((xint16) GI(a, "ledger"));
    }
    if (GB(r, "speciesLeftovers"))
        m->migflags |= MIGR_LEFTOVERS;
    m->mintrinsics = (unsigned short) GL(r, "intrinsicResistances");
    m->mextrinsics = (unsigned short) GL(r, "extrinsicResistances");
    m->seen_resistance = (unsigned long) jnum(J(r, "observedHeroResistances"));
    m->female = GB(st, "female");
    m->minvis = GB(st, "invisible");
    m->invis_blkd = GB(st, "invisibilityBlocked");
    m->perminvis = GB(st, "intrinsicallyInvisible");
    m->mcan = GB(st, "cancelled");
    m->mburied = GB(st, "buried");
    m->mundetected = GB(st, "undetected");
    m->mcansee = GB(st, "canSee");
    m->mrevived = GB(st, "revived");
    m->mcloned = GB(st, "cloned");
    m->mavenge = GB(st, "vengeful");
    m->mflee = GB(st, "fleeing");
    m->msleeping = GB(st, "sleeping");
    m->mstun = GB(st, "stunned");
    m->mcanmove = GB(st, "canMove");
    m->mconf = GB(st, "confused");
    m->mpeaceful = GB(st, "peaceful");
    m->mtrapped = GB(st, "trapped");
    m->mleashed = GB(st, "leashed");
    m->isshk = GB(st, "shopkeeper");
    m->isminion = GB(st, "minion");
    m->isgd = GB(st, "vaultGuard");
    m->ispriest = GB(st, "priest");
    m->iswiz = GB(st, "wizard");
    m->mtemplit = GB(st, "temporarilyLit");
    m->meverseen = GB(st, "everSeen");
    m->mspotted = GB(st, "currentlySpotted");
    m->mwandexp = GB(st, "wandExperienced");
    m->mgenmklev = GB(st, "generatedWithLevel");
    read_appearance(J(r, "appearance"), &ap_type, &appearance, &corpsenm);
    m->m_ap_type = ap_type, m->mappearance = appearance;
    if (GB(J(r, "appearance"), "descriptionKnown"))
        m->m_ap_type |= M_AP_F_DKNOWN;
    if (corpsenm != NON_PM) {
        newmcorpsenm(m);
        MCORPSENM(m) = corpsenm;
    }
    m->misc_worn_check = GL(r, "wornMask");
    if (GB(r, "gearRecheckPending"))
        m->misc_worn_check |= I_SPECIAL;
    m->weapon_check = KEYIX(LSK_WEAPONCHECK, GS(r, "weaponPreference"));
    if ((s = GS(w, "kind")) && !strcmp(s, "level worm"))
        m->wormno = (int) jid(J(w, "wormId"));
    else if (s && !strcmp(s, "detached segments"))
        m->wormno = GI(w, "segmentCount");
    read_monster_extra(m, J(r, "extra"));
    if (!nested)
        remember(&monmap, &nmons, &capmons, m->m_id, m);
    return m;
}

/* ---- RememberedGlyph (sections 5.1, 8.2) --------------------------------- */

static int
read_remembered_glyph(struct jv *g)
{
    const char *k = GS(g, "kind"), *s;

    if (!k || !strcmp(k, "unexplored"))
        return GLYPH_UNEXPLORED;
    if (!strcmp(k, "nothing"))
        return GLYPH_NOTHING;
    if (!strcmp(k, "invisible monster"))
        return GLYPH_INVISIBLE;
    if (!strcmp(k, "warning"))
        return warning_to_glyph(GI(g, "level"));
    if (!strcmp(k, "trap"))
        return cmap_to_glyph(trap_to_defsym(KEYIX(LSK_TRAP, GS(g, "trap"))));
    if (!strcmp(k, "terrain")) {
        static const char *const sets[] = { "main", "Mines", "Gehennom",
                                            "Fort Ludios", "Sokoban" };
        static const char *const altars[] = { "unaligned", "chaotic",
                                              "neutral", "lawful" };
        int cmap = KEYIX(LSK_MAPSYM, GS(g, "symbol")), set, a;

        if (cmap == S_altar) {
            a = lsk(altars, SIZE(altars), GS(g, "altarAlignment"));
            return GLYPH_ALTAR_OFF + (a < 0 ? 4 : a);
        }
        if (cmap >= S_vwall && cmap <= S_trwall) {
            set = lsk(sets, SIZE(sets), GS(g, "wallSet"));
            return GLYPH_CMAP_MAIN_OFF + (set < 0 ? 0 : set)
                       * (S_trwall - S_vwall + 1) + cmap - S_vwall;
        }
        return cmap < 0 ? GLYPH_UNEXPLORED : cmap_to_glyph(cmap);
    }
    if (!strcmp(k, "monster")) {
        int mndx = mndx_of(GS(g, "species"));
        boolean fem = (s = GS(g, "gender")) && !strcmp(s, "female");

        s = GS(g, "presentation");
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
        struct jv *d = J(g, "detail");
        boolean top = GB(g, "pileTop");
        const char *dk = GS(d, "kind");
        int mndx = mndx_of(GS(d, "species")), otyp;

        if (dk && !strcmp(dk, "corpse"))
            return mndx + (top ? GLYPH_BODY_PILETOP_OFF : GLYPH_BODY_OFF);
        if (dk && !strcmp(dk, "statue")) {
            boolean fem = (s = GS(d, "gender")) && !strcmp(s, "female");

            return mndx + (fem ? (top ? GLYPH_STATUE_FEM_PILETOP_OFF
                                      : GLYPH_STATUE_FEM_OFF)
                               : (top ? GLYPH_STATUE_MALE_PILETOP_OFF
                                      : GLYPH_STATUE_MALE_OFF));
        }
        if (dk && !strcmp(dk, "object class"))
            otyp = KEYIX(LSK_OBJCLASS, GS(d, "objectClass")); /* generic [n] */
        else
            otyp = otyp_of(GS(d, dk && !strcmp(dk, "appearance")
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
    const char *k = GS(g, "kind");

    if (!k || strcmp(k, "swallow"))
        return read_remembered_glyph(g);
    return GLYPH_SWALLOW_OFF + (mndx_of(GS(g, "species")) << 3)
           + KEYIX(LSK_MAPSYM, GS(g, "symbol")) - S_sw_tl;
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
        struct jv *e = JA(drawn, i);

        show_glyph(GI(e, "x"), GI(e, "y"), read_drawn_glyph(J(e, "glyph")));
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
        a->a[i] = GI(v, attr_names[i]);
}

/* a list of room IDs as one of u's room strings */
static void
read_room_list(struct jv *v, char *rooms, int size)
{
    int i;

    for (i = 0; i < jlen(v) && i < size - 1; i++)
        rooms[i] = (char) (jid(JA(v, i)) + ROOMOFFSET);
    rooms[i] = 0;
}

static int
hunger_of(const char *s)
{
    static const char *const names[] = { "satiated", "not hungry", "hungry",
                                         "weak", "fainting", "fainted",
                                         "starved" };
    int i = s ? lsk(names, SIZE(names), s) : -1;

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

    u.ux = GX(h, "position"), u.uy = GY(h, "position");
    u.ux0 = GX(h, "previousPosition"), u.uy0 = GY(h, "previousPosition");
    v = J(h, "direction");
    u.dx = GI(v, "dx"), u.dy = GI(v, "dy"), u.dz = GI(v, "dz");
    if (J(h, "travelTarget")->t == 'a')
        u.tx = GX(h, "travelTarget"), u.ty = GY(h, "travelTarget");
    level_of(J(h, "level"), &u.uz);
    level_of(J(h, "previousLevel"), &u.uz0);
    level_of(J(h, "destinationLevel"), &u.utolev);
    v = J(h, "destinationType");
    s = GS(v, "mechanism");
    u.utotype = UTOTYPE_NONE;
    if (u.utolev.dlevel) {
        if (s && !strcmp(s, "portal")) u.utotype |= UTOTYPE_PORTAL;
        else if (s && !strcmp(s, "falling")) u.utotype |= UTOTYPE_FALLING;
        else if (s && !strcmp(s, "stairs")) u.utotype |= UTOTYPE_ATSTAIRS;
        if (GB(v, "removePortal")) u.utotype |= UTOTYPE_RMPORTAL;
        if (GB(v, "deferred")) u.utotype |= UTOTYPE_DEFERRED;
    }
    level_of(J(h, "cameFromLevel"), &u.ucamefrom);
    u.umoved = GB(h, "moved");
    u.last_str_turn = GI(h, "corridorTurnBias");
    u.umovement = GI(h, "movementPoints");

    v = J(h, "experience");
    u.ulevel = GI(v, "currentLevel");
    u.ulevelmax = GI(v, "highestRecoverableLevel");
    u.ulevelpeak = GI(v, "highestLevelEver");
    u.uexp = GL(v, "experiencePoints");
    u.urexp = GL(v, "scoreExperience");
    for (i = 0; i < MAXULEV; i++) {
        u.uhpinc[i] = (xint16) jnum(JA(J(v, "levelHpGains"), i));
        u.ueninc[i] = (xint16) jnum(JA(J(v, "levelEnergyGains"), i));
    }
    v = J(h, "health");
    u.uhp = GI(v, "current"), u.uhpmax = GI(v, "maximum");
    u.uhppeak = GI(v, "peakMaximum");
    v = J(h, "energy");
    u.uen = GI(v, "current"), u.uenmax = GI(v, "maximum");
    u.uenpeak = GI(v, "peakMaximum");

    v = J(h, "polymorph");
    u.umonster = mndx_of(GS(v, "baseSpecies"));
    u.umonnum = mndx_of(GS(v, "currentSpecies"));
    u.mcham = (J(v, "chameleonBaseSpecies")->t == 's')
                  ? mndx_of(GS(v, "chameleonBaseSpecies")) : NON_PM;
    u.mh = GI(v, "currentHp"), u.mhmax = GI(v, "maximumHp");
    u.mtimedone = GI(v, "remainingTurns");
    read_attribute_set(J(v, "savedHumanCurrentAttributes"), &u.macurr);
    read_attribute_set(J(v, "savedHumanMaximumAttributes"), &u.mamax);
    u.mfemale = (s = GS(v, "savedHumanGender")) && !strcmp(s, "female");
    read_appearance(J(v, "appearance"), &ap_type, &appearance, &mndx);
    gy.youmonst.m_ap_type = ap_type, gy.youmonst.mappearance = appearance;

    v = J(h, "attributes");
    for (i = 0; i < A_MAX; i++) {
        a = J(v, attr_names[i]);
        u.acurr.a[i] = GI(a, "current");
        u.amax.a[i] = GI(a, "maximum");
        u.abon.a[i] = GI(a, "bonus");
        u.aexe.a[i] = GI(a, "exercise");
        u.atemp.a[i] = GI(a, "temporary");
        u.atime.a[i] = GI(a, "temporaryTimeout");
    }
    v = J(h, "properties");
    for (i = 1; i <= LAST_PROP; i++) {
        a = J(v, LSK_PROPERTY[i]);
        u.uprops[i].intrinsic = GL(a, "intrinsic");
        u.uprops[i].extrinsic = GL(a, "extrinsic");
        u.uprops[i].blocked = GL(a, "blocked");
    }
    v = J(h, "visionRanges");
    u.nv_range = GI(v, "night");
    u.xray_range = GI(v, "xray");
    u.unblind_telepat_range = GI(v, "unblindTelepathy");
    v = J(h, "hunger");
    u.uhunger = GI(v, "nutrition");
    u.uhs = hunger_of(GS(v, "category"));
    v = J(h, "alignment");
    u.ualign.type = align_of(GS(v, "type"));
    u.ualign.record = GI(v, "record");
    u.ualign.abuse = GI(v, "abuse");
    u.ualignbase[A_ORIGINAL] = align_of(GS(v, "baseOriginal"));
    u.ualignbase[A_CURRENT] = align_of(GS(v, "baseCurrent"));
    v = J(h, "luck");
    u.uluck = GI(v, "base"), u.moreluck = GI(v, "carriedBonus");
    v = J(h, "combatBonuses");
    u.uhitinc = GI(v, "toHit");
    u.udaminc = GI(v, "damage");
    u.uac = GI(v, "armorClass");
    u.uspellprot = GI(v, "spellProtection");
    u.usptime = GI(v, "spellProtectionRemaining");
    u.uspmtime = GI(v, "spellProtectionInterval");
    v = J(h, "prayer");
    u.ugangr = GI(v, "godAnger");
    u.ugifts = GI(v, "artifactGifts");
    u.ublessed = GI(v, "blessing");
    u.ublesscnt = GI(v, "blessingCooldown");
    u.uinvulnerable = GB(v, "invulnerable");
    u.udg_cnt = GI(v, "demigodTurns");
    v = J(h, "rooms");
    read_room_list(J(v, "currentRooms"), u.urooms, SIZE(u.urooms));
    read_room_list(J(v, "previousRooms"), u.urooms0, SIZE(u.urooms0));
    read_room_list(J(v, "enteredRooms"), u.uentered, SIZE(u.uentered));
    read_room_list(J(v, "currentShops"), u.ushops, SIZE(u.ushops));
    read_room_list(J(v, "previousShops"), u.ushops0, SIZE(u.ushops0));
    read_room_list(J(v, "enteredShops"), u.ushops_entered,
                   SIZE(u.ushops_entered));
    read_room_list(J(v, "leftShops"), u.ushops_left, SIZE(u.ushops_left));
    v = J(h, "trap");
    u.utrap = GI(v, "remainingTurns");
    i = lsk(trap_kinds, SIZE(trap_kinds), GS(v, "kind"));
    u.utraptype = i < 0 ? 0 : i;
    v = J(h, "swallowing");
    u.uswallow = GB(v, "active");
    u.uswldtim = GI(v, "swallowedTurns");
    v = J(h, "riding");
    u.ugallop = GI(v, "gallopTurns");
    u.urideturns = GL(v, "totalRidingTurns");
    v = J(h, "punishment");
    u.bc_felt = GI(v, "feltMask");
    /* listed bottom-up: the chain last is BCPOS_CHAIN (chain on top) */
    u.bc_order = jlen(J(v, "displayOrder")) == 2
                     ? ((s = jstr(JA(J(v, "displayOrder"), 1)))
                        && !strcmp(s, "chain") ? 1 : 2)
                     : 0;
    u.bglyph = read_remembered_glyph(J(v, "ballUnderlyingGlyph"));
    u.cglyph = read_remembered_glyph(J(v, "chainUnderlyingGlyph"));
    if (u.bglyph == GLYPH_UNEXPLORED && !J(v, "ball")->t) /* never punished: */
        u.bglyph = 0;                    /* the zeroed start (livesnap.c) */
    if (u.cglyph == GLYPH_UNEXPLORED && !J(v, "chain")->t)
        u.cglyph = 0;
    gu.unweapon = GB(J(h, "equipment"), "showBashingReminder");

    v = J(h, "skills");
    u.weapon_slots = GI(v, "slots");
    u.skills_advanced = GI(v, "advances");
    for (i = 0; i < u.skills_advanced && i < P_SKILL_LIMIT; i++)
        u.skill_record[i] = KEYIX(LSK_SKILL,
                                  jstr(JA(J(v, "advancementHistory"), i)));
    for (i = 0; i < P_NUM_SKILLS; i++) {
        a = J(J(v, "skills"), LSK_SKILL[i]);
        u.weapon_skills[i].skill = GI(a, "current");
        u.weapon_skills[i].max_skill = GI(a, "maximum");
        u.weapon_skills[i].advance = GI(a, "advance");
    }
    u.twoweap = GB(v, "twoWeaponing");
    v = J(h, "spells");
    for (i = 0; i < MAXSPELL; i++) {
        a = JA(v, i);
        svs.spl_book[i].sp_id = a->t ? otyp_of(GS(a, "spell")) : NO_SPELL;
        svs.spl_book[i].sp_lev = GI(a, "level");
        svs.spl_book[i].sp_know = GI(a, "knowledge");
    }

    v = J(h, "conduct");
    u.uconduct.unvegetarian = GL(v, "animalFood");
    u.uconduct.unvegan = GL(v, "animalProduct");
    u.uconduct.food = GL(v, "food");
    u.uconduct.gnostic = GL(v, "gnostic");
    u.uconduct.weaphit = GL(v, "weaponHits");
    u.uconduct.killer = GL(v, "kills");
    u.uconduct.literate = GL(v, "literate");
    u.uconduct.polypiles = GL(v, "objectPolymorphs");
    u.uconduct.polyselfs = GL(v, "selfPolymorphs");
    u.uconduct.wishes = GL(v, "wishes");
    u.uconduct.wisharti = GL(v, "artifactWishes");
    u.uconduct.hf_reserved1 = GL(v, "historicElbereth");
    u.uconduct.sokocheat = GL(v, "sokobanCheats");
    u.uconduct.pets = GL(v, "petsObtained");
    u.uconduct.reserved1 = GL(v, "reserved1");
    u.uconduct.reserved2 = GL(v, "reserved2");
    u.uconduct.reserved3 = GL(v, "reserved3");
    u.uconduct.reserved4 = GL(v, "reserved4");
    v = J(h, "roleplay");
    u.uroleplay.blind = GB(v, "blind");
    u.uroleplay.nudist = GB(v, "nudist");
    u.uroleplay.deaf = GB(v, "deaf");
    u.uroleplay.pauper = GB(v, "pauper");
    u.uroleplay.reroll = GB(v, "rerollEnabled");
    u.uroleplay.numbones = GL(v, "bonesFilesLoaded");
    u.uroleplay.numrerolls = GL(v, "rerollsUsed");
    v = J(h, "events");
    u.uevent.minor_oracle = GB(v, "minorOracle");
    u.uevent.major_oracle = GB(v, "majorOracle");
    u.uevent.read_tribute = GB(v, "readTribute");
    u.uevent.qcalled = GB(v, "questCalled");
    u.uevent.qexpelled = GB(v, "questExpelled");
    u.uevent.qcompleted = GB(v, "questCompleted");
    u.uevent.uheard_tune = GI(v, "castleTuneKnowledge");
    u.uevent.uopened_dbridge = GB(v, "openedCastleDrawbridge");
    u.uevent.invoked = GB(v, "invoked");
    u.uevent.gehennom_entered = GB(v, "enteredGehennom");
    u.uevent.uhand_of_elbereth = GI(v, "handOfElbereth");
    u.uevent.udemigod = GB(v, "demigod");
    u.uevent.uvibrated = GB(v, "vibratingSquare");
    u.uevent.ascended = GB(v, "ascended");
    u.uevent.amulet_wish = GB(v, "amuletWish");
    v = J(h, "possessions");
    u.uhave.amulet = GB(v, "amulet");
    u.uhave.bell = GB(v, "bell");
    u.uhave.book = GB(v, "book");
    u.uhave.menorah = GB(v, "candelabrum");
    u.uhave.questart = GB(v, "questArtifact");
    v = J(h, "achievements");
    (void) memset(u.uachieved, 0, sizeof u.uachieved);
    for (i = 0; i < jlen(v) && i < SIZE(u.uachieved) - 1; i++) {
        a = JA(v, i);
        u.uachieved[i] = KEYIX(LSK_ACHIEVEMENT, GS(a, "achievement"));
        if ((s = GS(a, "gender")) && !strcmp(s, "female"))
            u.uachieved[i] = -u.uachieved[i];
    }
    u.umortality = GI(h, "mortality");
    u.ugrave_arise = (J(h, "graveAriseSpecies")->t == 's')
                         ? mndx_of(GS(h, "graveAriseSpecies")) : NON_PM;
    u.umoney0 = GL(h, "moneyAtStart");
    u.uinvault = GI(h, "vaultTurns");
    u.usleep = GL(h, "sleepStartMove");
    u.ulycn = (J(h, "lycanthropeSpecies")->t == 's')
                  ? mndx_of(GS(h, "lycanthropeSpecies")) : NON_PM;
    u.usick_type = 0;
    for (i = 0; i < jlen(e = J(h, "sicknessKinds")); i++)
        u.usick_type |= !strcmp(jstr(JA(e, i)), "food poisoning")
                            ? SICK_VOMITABLE : SICK_NONVOMITABLE;
    u.umconf = GI(h, "confuseMonsterCharges");
    u.ucreamed = GI(h, "creamBlindnessTurns");
    u.uinwater = GB(h, "inWater");
    u.uedibility = GB(h, "canSenseUnsafeFood");
    u.ucleansed = GL(h, "lastCleansedMove");
    u.uburied = GB(h, "buried");
    u.uundetected = GB(h, "undetected");
    u.uhandedness = (s = GS(h, "handedness")) && !strcmp(s, "left-handed");
}

/* the hero's references to objects and monsters */
static void
link_hero(struct jv *h)
{
    struct jv *e = J(h, "equipment"), *p = J(h, "punishment");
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
        *slots[i].slot = OBJ_BY_ID(jid(J(e, slots[i].key)));
    uskin = OBJ_BY_ID(jid(J(e, "skin")));
    uball = OBJ_BY_ID(jid(J(p, "ball")));
    uchain = OBJ_BY_ID(jid(J(p, "chain")));
    u.ustuck = MON_BY_ID(jid(J(J(h, "swallowing"), "stuckTo")));
    u.usteed = MON_BY_ID(jid(J(J(h, "riding"), "steed")));
}

/* ---- 8, 9: a level document ---------------------------------------------- */

extern void ext_hero_track(int *count, int *next, coord **slots); /* track.c */
extern void ext_set_hero_track(int count, int next);               /* track.c */
extern int ext_op_set_description(int, int, const char *, int, int); /* ext.c */
extern const struct symparse loadsyms[];

static void
read_rect(struct jv *v, coordxy *lx, coordxy *ly, coordxy *hx, coordxy *hy)
{
    *lx = GI(v, "lowX"), *hx = GI(v, "highX");
    *ly = GI(v, "lowY"), *hy = GI(v, "highY");
}

static void
read_dest(struct jv *v, dest_area *d)
{
    read_rect(J(v, "area"), &d->lx, &d->ly, &d->hx, &d->hy);
    read_rect(J(v, "exclusionArea"), &d->nlx, &d->nly, &d->nhx, &d->nhy);
}

static void
read_level_flags(struct jv *v)
{
    struct levelflags *f = &svl.level.flags;

    f->nfountains = GI(v, "fountainCount");
    f->nsinks = GI(v, "sinkCount");
    f->has_shop = GB(v, "hasShop");
    f->has_vault = GB(v, "hasVault");
    f->has_zoo = GB(v, "hasZoo");
    f->has_court = GB(v, "hasCourt");
    f->has_morgue = GB(v, "hasMorgue");
    f->has_beehive = GB(v, "hasBeehive");
    f->has_barracks = GB(v, "hasBarracks");
    f->has_temple = GB(v, "hasTemple");
    f->has_swamp = GB(v, "hasSwamp");
    f->noteleport = GB(v, "noTeleport");
    f->hardfloor = GB(v, "hardFloor");
    f->nommap = GB(v, "noMagicMapping");
    f->hero_memory = GB(v, "heroMemory");
    f->shortsighted = GB(v, "shortSightedMonsters");
    f->graveyard = GB(v, "graveyard");
    f->sokoban_rules = GB(v, "sokobanRules");
    f->is_maze_lev = GB(v, "maze");
    f->is_cavernous_lev = GB(v, "cavernous");
    f->arboreal = GB(v, "arboreal");
    f->has_town = GB(v, "hasTown");
    f->wizard_bones = GB(v, "wizardBones");
    f->corrmaze = GB(v, "corridorMaze");
    f->rndmongen = GB(v, "randomMonsterGeneration");
    f->deathdrops = GB(v, "deathDrops");
    f->noautosearch = GB(v, "noAutoSearch");
    f->fumaroles = GB(v, "fumaroles");
    f->stormy = GB(v, "stormy");
    f->temperature = GI(v, "temperature");
    f->stasis_until = GL(v, "stasisUntilMove");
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

    return JA(J(c->columns, k), c->i);
}

static void
read_map(struct jv *map)
{
    struct jv *cols = J(map, "columns"), *mem = J(map, "memory"),
              *glyphs = J(mem, "rememberedGlyph"),
              *seen = J(mem, "lastSeenTerrain");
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
                lev->roomno = lskv(LSK_ROOMSEARCH, s, NO_ROOM);
            else if (column_cell("room", &c)->t == 's')
                lev->roomno = jid(column_cell("room", &c)) + ROOMOFFSET;
            else
                lev->roomno = NO_ROOM;
            lev->glyph = glyphs->t == 'a' ? read_remembered_glyph(JA(glyphs, c.i))
                                          : GLYPH_UNEXPLORED;
            t = KEYIX(LSK_TERRAIN, jstr(JA(seen, c.i)));
            svl.lastseentyp[x][y] = t < 0 ? STONE : t;
        }
}

static void
read_rooms(struct jv *L)
{
    struct jv *rooms = J(L, "rooms"), *order = J(L, "roomOrder");
    int k, i;

    svn.nroom = gn.nsubroom = 0;
    for (k = 0; k < jlen(order); k++) {
        int slot = (int) jid(JA(order, k));
        struct jv *r = &absent;
        struct mkroom *m;

        for (i = 0; i < jlen(rooms); i++)
            if (jid(J(&rooms->v[i], "id")) == slot)
                r = &rooms->v[i];
        if (slot < 0 || slot >= SIZE(svr.rooms))
            continue;
        m = &svr.rooms[slot];
        (void) memset(m, 0, sizeof *m);
        read_rect(J(r, "bounds"), &m->lx, &m->ly, &m->hx, &m->hy);
        m->rtype = KEYIX(LSK_ROOMTYPE, GS(r, "type"));
        m->orig_rtype = KEYIX(LSK_ROOMTYPE, GS(r, "originalType"));
        m->rlit = GB(r, "lit");
        m->needfill = GB(r, "needsFilling")
                          ? (J(r, "fillingMode")->t == 's' ? 2 : 1) : 0;
        m->needjoining = GB(r, "needsJoining");
        m->fdoor = GI(r, "firstDoorIndex");
        m->doorct = GI(r, "doorCount");
        m->irregular = GB(r, "irregular");
        m->roomnoidx = GI(r, "roomNumberIndex");
        m->nsubrooms = 0;
        for (i = 0; i < jlen(J(r, "subrooms")) && i < MAX_SUBROOMS; i++)
            m->sbrooms[m->nsubrooms++]
                = &svr.rooms[jid(JA(J(r, "subrooms"), i))];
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
        svd.doors[i].x = (coordxy) jnum(JA(JA(doors, i), 0));
        svd.doors[i].y = (coordxy) jnum(JA(JA(doors, i), 1));
    }
    gd.doorindex = n;
}

/* the ID's entry in an entity map, by its key */
static struct jv *
entry(struct jv *map, const char *prefix, long id)
{
    char b[64];

    Sprintf(b, "%s:%ld", prefix, id);
    return J(map, b);
}

/* an object chain in a list's order (the IDs in `ids`) */
static struct obj *
chain_objects(struct jv *ids, int where, struct monst *carrier,
              struct obj *container)
{
    struct obj *head = 0, **tail = &head, *o;
    int i;

    for (i = 0; i < jlen(ids); i++) {
        if (!(o = OBJ_BY_ID(jid(JA(ids, i)))))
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
        struct obj *o = OBJ_BY_ID(jid(J(r, "id")));

        read_object_monster(o, r);
        o->cobj = chain_objects(J(r, "contents"), OBJ_CONTAINED,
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

        m->minvent = chain_objects(J(r, "inventory"), OBJ_MINVENT, m,
                                   (struct obj *) 0);
        m->mw = OBJ_BY_ID(jid(J(r, "wielded")));
    }
}

static void
read_traps(struct jv *traps, struct jv *order)
{
    struct trap **tail = &gf.ftrap;
    int i;

    for (i = 0; i < jlen(order); i++) {
        const char *id = jstr(JA(order, i));
        struct jv *r = J(traps, id ? id : "");
        struct trap *t = newtrap();

        (void) memset(t, 0, sizeof *t);
        t->tx = GX(r, "position"), t->ty = GY(r, "position");
        t->ttyp = KEYIX(LSK_TRAP, GS(r, "type"));
        level_of(J(r, "destinationLevel"), &t->dst);
        t->tseen = GB(r, "seen");
        t->once = GB(r, "triggeredOnce");
        t->madeby_u = GB(r, "madeByHero");
        if (J(r, "destinationPosition")->t == 'a') {
            t->teledest.x = GX(r, "destinationPosition");
            t->teledest.y = GY(r, "destinationPosition");
        }
        if (J(r, "launchPosition")->t == 'a') {
            t->launch.x = GX(r, "launchPosition");
            t->launch.y = GY(r, "launchPosition");
            t->launch2.x = GX(r, "secondaryLaunchPosition");
            t->launch2.y = GY(r, "secondaryLaunchPosition");
        }
        if (t->ttyp == PIT || t->ttyp == SPIKED_PIT)
            t->conjoined = GI(r, "adjacentPitMask");
        if (t->ttyp == SQKY_BOARD)
            t->tnote = GI(r, "noteIndex");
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
        const char *id = jstr(JA(order, i));
        struct jv *r = J(engrs, id ? id : "");
        const char *txt[text_states], *full[text_states];
        unsigned smem = 1;
        int k;
        struct engr *e;

        txt[actual_text] = GS(r, "actualText");
        txt[remembered_text] = GS(r, "rememberedText");
        txt[pristine_text] = GS(r, "pristineText");
        /* the storage keeps any wiped-off prefix (9.2 recoverableText) */
        full[actual_text] = GS(r, "recoverableText");
        full[remembered_text] = GS(r, "recoverableRememberedText");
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
        e->engr_x = GX(r, "position"), e->engr_y = GY(r, "position");
        for (k = 0; k < text_states; k++) {
            char *base = engr_text_space(e) + k * smem;

            Strcpy(base, full[k]);
            e->engr_txt[k] = base + strlen(full[k]) - strlen(txt[k]);
        }
        e->engr_time = GL(r, "completionMove");
        k = lsk(types, SIZE(types), GS(r, "type"));
        e->engr_type = k < 0 ? DUST : k;
        e->engr_szeach = smem;
        e->engr_alloc = smem * 3;
        e->guardobjects = GB(r, "guardsObjects");
        e->nowipeout = GB(r, "wipeproof");
        e->eread = GB(r, "read");
        e->erevealed = GB(r, "revealed");
    }
}

static void
read_stairs(struct jv *stairs, struct jv *order)
{
    int i;

    /* stairway_add() puts each new one first */
    for (i = jlen(order) - 1; i >= 0; i--) {
        const char *id = jstr(JA(order, i));
        struct jv *r = J(stairs, id ? id : "");
        d_level to;

        level_of(J(r, "destinationLevel"), &to);
        stairway_add(GX(r, "position"), GY(r, "position"), GB(r, "up"),
                     GB(r, "ladder"), &to);
        gs.stairs->u_traversed = GB(r, "traversedByHero");
    }
}

/* the light sources a part lists, in their chain order */
static void
read_light_sources(struct jv *lights, struct jv *order)
{
    int i;

    /* new_light_source() puts each new one first */
    for (i = jlen(order) - 1; i >= 0; i--) {
        const char *id = jstr(JA(order, i));
        struct jv *r, *t;
        anything any;
        coordxy x = 0, y = 0;

        if (!id) {  /* a reference: "<part>#/entities/lightSources/<id>" */
            id = jstr(J(JA(order, i), "$ref"));
            id = id ? strrchr(id, '/') + 1 : "";
        }
        r = J(lights, id);
        t = J(r, "target");
        any = cg.zeroany;
        if (GB(r, "heroAttached")) {
            any.a_monst = &gy.youmonst;
            x = u.ux, y = u.uy;
            new_light_source(x, y, GI(r, "radius"), LS_MONSTER, &any);
        } else if (!strncmp(id, "light:object:", 13)) {
            struct obj *o = OBJ_BY_ID(jid(t));

            if (!o)
                continue;
            any.a_obj = o;
            (void) get_obj_location(o, &x, &y, CONTAINED_TOO | BURIED_TOO);
            new_light_source(x, y, GI(r, "radius"), LS_OBJECT, &any);
        } else {
            struct monst *m = MON_BY_ID(jid(t));

            if (!m)
                continue;
            any.a_monst = m;
            new_light_source(m->mx, m->my, GI(r, "radius"), LS_MONSTER, &any);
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
        struct jv *z = JA(zones, i);
        struct exclusion_zone *ez
            = (struct exclusion_zone *) alloc(sizeof *ez);

        t = lsk(types, SIZE(types), GS(z, "type"));
        ez->zonetype = t < 0 ? LR_TELE : t;
        read_rect(J(z, "rectangle"), &ez->lx, &ez->ly, &ez->hx, &ez->hy);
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
        struct jv *r = JA(cems, i);
        struct cemetery *c = (struct cemetery *) alloc(sizeof *c);
        const char *s;

        (void) memset(c, 0, sizeof *c);
        Strcpy(c->who, (s = GS(r, "who")) ? s : "");
        Strcpy(c->how, (s = GS(r, "deathReason")) ? s : "");
        Strcpy(c->when, (s = GS(r, "deathDatetime")) ? s : "");
        c->frpx = GX(r, "position"), c->frpy = GY(r, "position");
        c->bonesknown = GB(r, "known");
        *tail = c, tail = &c->next;
    }
}

static void
read_shop_damage(struct jv *dmgs)
{
    struct damage **tail = &svl.level.damagelist;
    int i;

    for (i = 0; i < jlen(dmgs); i++) {
        struct jv *r = JA(dmgs, i);
        struct damage *d = (struct damage *) alloc(sizeof *d);
        int fl;

        (void) memset(d, 0, sizeof *d);
        d->when = GL(r, "createdMove");
        d->cost = GL(r, "repairCost");
        d->place.x = GX(r, "position"), d->place.y = GY(r, "position");
        read_terrain_flag_state(J(r, "originalTerrain"), &d->typ, &fl);
        d->flags = (uchar) fl;
        *tail = d, tail = &d->next;
    }
}

/* ai.mazesofmenace.phase2.map-descriptions.v1 */
static void
read_map_descriptions(struct jv *ext)
{
    struct jv *ds = J(J(ext, "ai.mazesofmenace.phase2.map-descriptions.v1"),
                      "descriptions");
    int i, k;

    for (i = 0; i < jlen(ds); i++) {
        struct jv *d = JA(ds, i);
        const char *g = GS(d, "glyph");
        int sym = 0, color = NO_COLOR;

        if (g && g[0] && !g[1]) {
            sym = -(int) (unsigned char) g[0];
        } else if (g) {
            for (k = 0; loadsyms[k].range; k++)
                if (loadsyms[k].range == SYM_PCHAR
                    && !strcmp(loadsyms[k].name, g))
                    sym = loadsyms[k].idx + 1;
        }
        if (GS(d, "color"))
            for (k = 0; k < CLR_MAX; k++)
                if (!strcmp(c_obj_colors[k], GS(d, "color")))
                    color = k;
        (void) ext_op_set_description(GX(d, "position"), GY(d, "position"),
                                      GS(d, "text"), sym, color);
    }
}

extern NhRegion *ext_add_gas_cloud(NhRect *, int, int);   /* region.c */

/* 9.7: the level's gas clouds, in table order; `moves` is when the level
   was last active (expirationMove is that plus the time to live) */
static void
read_regions(struct jv *regions, struct jv *order, long moves)
{
    int i, k;

    for (i = 0; i < jlen(order); i++) {
        const char *id = jstr(JA(order, i)), *s;
        struct jv *r = J(regions, id ? id : ""), *rects = J(r, "rectangles"),
                  *a = J(r, "attachment"), *mons = J(r, "monstersInside");
        NhRect *rr = (NhRect *) alloc((jlen(rects) + 1) * sizeof (NhRect));
        NhRegion *reg;
        int cap;

        for (k = 0; k < jlen(rects); k++) {
            struct jv *x = JA(rects, k);

            rr[k].lx = GI(x, "lowX"), rr[k].hx = GI(x, "highX");
            rr[k].ly = GI(x, "lowY"), rr[k].hy = GI(x, "highY");
        }
        reg = ext_add_gas_cloud(rr, jlen(rects), GI(r, "damage"));
        free(rr);
        s = GS(a, "kind");
        reg->attach_2_u = s && !strcmp(s, "hero");
        reg->attach_2_m = (s && !strcmp(s, "monster"))
                              ? (unsigned) jid(J(a, "monster")) : 0;
        reg->enter_msg = (s = GS(r, "enterMessage")) ? dupstr(s) : 0;
        reg->leave_msg = (s = GS(r, "leaveMessage")) ? dupstr(s) : 0;
        reg->ttl = J(r, "expirationMove")->t == 's' || J(r, "expirationMove")->t == 'n'
                       ? GL(r, "expirationMove") - moves : -1L;
        reg->player_flags = (GB(r, "heroInside") ? REG_HERO_INSIDE : 0)
                            | (GB(r, "blamedOnHero") ? 0 : REG_NOT_HEROS);
        free(reg->monsters);
        cap = GI(r, "monsterRosterCapacity");
        if (cap < jlen(mons))
            cap = jlen(mons);
        reg->max_monst = cap;
        reg->monsters = cap ? (unsigned *) alloc(cap * sizeof (unsigned)) : 0;
        reg->n_monst = jlen(mons);
        for (k = 0; k < reg->n_monst; k++)
            reg->monsters[k] = (unsigned) jid(JA(mons, k));
        reg->visible = GB(r, "visible");
    }
}

/* Floor monsters and objects of a level onto the map, in their orders. */
static void
place_level_entities(struct jv *L)
{
    struct jv *ord = J(L, "ordering"), *piles = J(ord, "piles");
    struct monst *m, **mtail = &fmon;
    struct obj *o;
    int i, k;

    for (i = 0; i < jlen(J(ord, "monsters")); i++) {
        if (!(m = MON_BY_ID(jid(JA(J(ord, "monsters"), i)))))
            continue;
        m->nmon = 0;
        *mtail = m, mtail = &m->nmon;
        if (m->mx && !(m->mstate & (MON_DETACH | MON_MIGRATING)))
            svl.level.monsters[m->mx][m->my] = m;
    }
    fobj = chain_objects(J(ord, "floorObjects"), OBJ_FLOOR,
                         (struct monst *) 0, (struct obj *) 0);
    svl.level.buriedobjlist = chain_objects(J(ord, "buriedObjects"),
                                            OBJ_BURIED, (struct monst *) 0,
                                            (struct obj *) 0);
    for (i = 0; i < jlen(piles); i++) {
        struct jv *p = JA(piles, i), *ids = J(p, "objects");
        coordxy x = GX(p, "at"), y = GY(p, "at");
        struct obj **tail = &svl.level.objects[x][y];

        for (k = 0; k < jlen(ids); k++) {
            if (!(o = OBJ_BY_ID(jid(JA(ids, k)))))
                continue;
            o->ox = x, o->oy = y;
            *tail = o, tail = &o->nexthere;
        }
        *tail = 0;
    }
    for (o = svl.level.buriedobjlist; o; o = o->nobj) {
        struct jv *r = entry(J(J(L, "entities"), "objects"), "object", o->o_id);

        o->ox = GX(r, "position"), o->oy = GY(r, "position");
    }
}

/* 9.6: the level's long worms, their segments put on the map */
static void
read_worms(struct jv *worms)
{
    static coord segs[COLNO * ROWNO];
    int i, k;

    for (i = 0; i < jlen(worms); i++) {
        struct jv *w = &worms->v[i], *sg = J(w, "segments");
        struct monst *m = MON_BY_ID(jid(J(w, "monster")));
        int n = jlen(sg) < SIZE(segs) ? jlen(sg) : SIZE(segs);

        if (!m || !m->wormno)
            continue;
        for (k = 0; k < n; k++) {
            segs[k].x = (coordxy) jnum(JA(JA(sg, k), 0));
            segs[k].y = (coordxy) jnum(JA(JA(sg, k), 1));
        }
        ext_set_worm(m, segs, n, GL(w, "nextGrowthMove"));
    }
}

/* Build a level from its document as the level in memory (u.uz is its
   address).  Its timers, which the global part schedules, come later. */
static void
read_level(struct jv *L)
{
    struct jv *ents = J(L, "entities"), *ord = J(L, "ordering"),
              *track = J(L, "heroTrack");
    int i, cap;
    coord *slots;
    int count, next;

    clear_level_structures();
    read_level_flags(J(L, "flags"));
    read_dest(J(J(L, "arrival"), "upDestination"), &svu.updest);
    read_dest(J(J(L, "arrival"), "downDestination"), &svd.dndest);
    read_map(J(L, "map"));
    read_doors(J(L, "doors"));
    read_rooms(L);
    read_objects(J(ents, "objects"));
    read_monsters(J(ents, "monsters"));
    place_level_entities(L);
    read_worms(J(ents, "worms"));
    read_traps(J(ents, "traps"), J(ord, "traps"));
    read_engravings(J(ents, "engravings"), J(ord, "engravings"));
    read_stairs(J(ents, "stairs"), J(ord, "stairs"));
    read_cemetery(J(ents, "cemetery"));
    read_shop_damage(J(ents, "shopDamage"));
    read_exclusions(J(L, "exclusions"));
    for (i = 0; i < jlen(J(L, "rooms")); i++) {
        struct jv *r = &J(L, "rooms")->v[i];
        long slot = jid(J(r, "id"));

        if (slot >= 0 && slot < SIZE(svr.rooms))
            svr.rooms[slot].resident = MON_BY_ID(jid(J(r, "resident")));
    }
    cap = GI(L, "regionAllocationCapacity");
    if (cap > 0) {
        gr.regions = (NhRegion **) alloc(cap * sizeof (NhRegion *));
        gm.max_regions = cap;
    }
    read_regions(J(ents, "regions"), J(ord, "regions"), GL(L, "lastActiveMove"));
    ext_hero_track(&count, &next, &slots);
    for (i = 0; i < 100; i++) {
        slots[i].x = (coordxy) jnum(JA(JA(J(track, "slots"), i), 0));
        slots[i].y = (coordxy) jnum(JA(JA(J(track, "slots"), i), 1));
    }
    ext_set_hero_track(GI(track, "count"), GI(track, "nextIndex"));
    read_light_sources(J(ents, "lightSources"), J(ord, "lightSources"));
}

/* ---- 4.2-4.6: identity, time, RNG, player, gameplay flags ----------------- */

extern isaac64_ctx *ext_rng_context(int which);   /* rnd.c: 0 core, 1 disp */

static void
read_identity(struct jv *v)
{
    svc.context.ident = (unsigned) GL(v, "nextEntity");
    svt.timer_id = (unsigned long) GL(v, "nextTimer");
    gh.hero_seq = GL(v, "heroSequence");
}

static void
read_rng_stream(struct jv *v, isaac64_ctx *c)
{
    int i;

    c->a = jhex(J(v, "accumulator"));
    c->b = jhex(J(v, "lastResult"));
    c->c = jhex(J(v, "counter"));
    c->n = GI(v, "remaining");
    for (i = 0; i < ISAAC64_SZ; i++) {
        c->m[i] = jhex(JA(J(v, "memory"), i));
        c->r[i] = jhex(JA(J(v, "results"), i));
    }
}

/* the player's choices, before the game is set up from them */
static void
read_character(struct jv *p, struct jv *gameplay_flags)
{
    const char *s;
    int i;

    Strcpy(svp.plname, (s = GS(p, "name")) ? s : "");
    if ((i = KEYIX(LSK_ROLE, GS(p, "role"))) >= 0)
        flags.initrole = i;
    if ((i = KEYIX(LSK_RACE, GS(p, "race"))) >= 0)
        flags.initrace = i;
    flags.initgend = (s = GS(p, "initialGender")) && !strcmp(s, "female");
    for (i = 0; i < ROLE_ALIGNS; i++)
        if (aligns[i].value == align_of(GS(p, "alignment")))
            flags.initalign = i;
    flags.pantheon = KEYIX(LSK_PANTHEON,
                           GS(gameplay_flags, "selectedPantheon"));
}

/* The rest of PlayerIdentity.  The rc file sets pettype, which a game
   cannot change (preferredPet null stands for "none" and "random"). */
static void
read_player(struct jv *p)
{
    const char *s;

    /* named now, so plnamesuffix() does not ask (read_character() sets
       it again, past the suffix stripping) */
    Strcpy(svp.plname, (s = GS(p, "name")) ? s : "");
    flags.female = (s = GS(p, "gender")) && !strcmp(s, "female");
    Strcpy(svp.pl_character, (s = GS(p, "characterCode")) ? s : "");
    Strcpy(gd.dogname, (s = GS(p, "dogName")) ? s : "");
    Strcpy(gc.catname, (s = GS(p, "catName")) ? s : "");
    Strcpy(gh.horsename, (s = GS(p, "horseName")) ? s : "");
    Strcpy(svp.pl_fruit, (s = GS(p, "fruitName")) ? s : "");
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
        if ((c = KEYIX(LSK_OBJCLASS, jstr(JA(a, i)))) >= 0)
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
        flags.end_disclose[i] = disclosure_char(GS(d, slots[i]));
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

    flags.acoustics = GB(g, "acoustics");
    flags.autodig = GB(g, "autoDig");
    flags.autoquiver = GB(g, "autoQuiver");
    flags.autoopen = GB(g, "autoOpen");
    flags.beginner = GB(g, "beginner");
    flags.biff = GB(g, "mailEnabled");
    flags.bones = GB(g, "bonesEnabled");
    flags.confirm = GB(g, "confirmTameAttack");
    flags.debug = GB(g, "debugMode");
    flags.explore = GB(g, "exploreMode");
    flags.help = GB(g, "helpEnabled");
    flags.tips = GB(g, "tipsEnabled");
    flags.tutorial = GB(g, "tutorialEnabled");
    flags.ignintr = GB(g, "ignoreInterrupts");
    flags.ins_chkpt = GB(g, "insuranceCheckpoint");
    flags.invlet_constant = GB(g, "constantInventoryLetters");
    flags.mention_decor = GB(g, "mentionDecor");
    flags.mention_walls = GB(g, "mentionWalls");
    flags.nap = GB(g, "timedDelay");
    flags.nopick_dropped = !GB(g, "pickupDropped");
    flags.pickup = GB(g, "pickup");
    flags.pickup_stolen = GB(g, "pickupStolen");
    flags.pickup_thrown = GB(g, "pickupThrown");
    flags.pushweapon = GB(g, "pushOldWeapon");
    flags.quick_farsight = GB(g, "quickFarsight");
    flags.rest_on_space = GB(g, "restOnSpace");
    flags.safe_dog = GB(g, "safePet");
    flags.safe_wait = GB(g, "safeWait");
    iflags.cmdassist = GB(g, "commandAssistance");
    iflags.fireassist = GB(g, "fireAssist");
    iflags.autodescribe = GB(g, "autoDescribe");
    iflags.status_updates = GB(g, "statusUpdates");
    flags.armorstatus = GB(g, "armorStatus");
    flags.dark_room = GB(g, "darkRoom");
    flags.goldX = GB(g, "goldUsesUnknownClass");
    flags.implicit_uncursed = GB(g, "implicitUncursed");
    flags.lit_corridor = GB(g, "litCorridor");
    flags.end_own = GB(g, "showOwnScores");
    flags.showexp = GB(g, "showExperience");
    flags.showscore = GB(g, "showScore");
    flags.showvers = GB(g, "showVersion");
    flags.silent = GB(g, "silentBell");
    flags.sortpack = GB(g, "sortInventory");
    flags.sparkle = GB(g, "sparkleEffects");
    flags.standout = GB(g, "standoutMore");
    flags.terrainstatus = GB(g, "terrainStatus");
    flags.time = GB(g, "showTime");
    flags.tombstone = GB(g, "tombstone");
    flags.verbose = GB(g, "verboseCombat");
    flags.weaponstatus = GB(g, "weaponStatus");
    flags.showrace = GB(g, "showHeroAsRace");
    flags.travelcmd = GB(g, "travelCommandEnabled");
    flags.made_fruit = GB(g, "fruitCreated");
    a11y.accessiblemsg = GB(g, "accessibleMessages");
    iflags.altmeta = GB(g, "combineMetaEscape");
    iflags.wc_eight_bit_input = GB(g, "eightBitInput");
    iflags.extmenu = GB(g, "extendedCommandMenu");
    iflags.force_invmenu = GB(g, "inventorySelectionMenus");
    iflags.herecmd_menu = GB(g, "locationCommandMenu");
    iflags.query_menu = GB(g, "queryMenus");
    iflags.wc_popup_dialog = GB(g, "popupDialogs");
    iflags.showdamage = GB(g, "showDamageMessages");
    iflags.pricequotes = GB(g, "showPriceQuotes");
    a11y.mon_notices = GB(g, "announceMonsterSpots");
    a11y.mon_movement = GB(g, "announceMonsterMovement");
    a11y.glyph_updates = GB(g, "announceMapChanges");
    flags.paranoia_bits = GL(g, "paranoidConfirmations");
    flags.versinfo = GL(g, "versionComponents");
    flags.autounlock = GL(g, "autoUnlockActions");
    flags.pile_limit = GI(g, "pileLimit");
    flags.end_top = GI(g, "scoreListTop");
    flags.end_around = GI(g, "scoreListAround");
    flags.pickup_burden = KEYIX(LSK_BURDEN, GS(g, "pickupBurden"));
    flags.pantheon = KEYIX(LSK_PANTHEON, GS(g, "selectedPantheon"));
    flags.vanq_sortmode = max(0, zkey(LSK_VANQSORT, GS(g, "vanquishedSort")));
    flags.suppress_alert = version_bits(GS(g, "suppressAlertsBefore"));
    flags.discosort = "osca"[max(0, zkey(LSK_DISCOSORT,
                                         GS(g, "discoverySort")))];
    flags.sortloot = "nlf"[max(0, zkey(LSK_LOOTSORT, GS(g, "lootSort")))];
    read_class_list(J(g, "inventoryClassOrder"), flags.inv_order,
                    (int) sizeof flags.inv_order);
    read_class_list(J(g, "pickupClasses"), flags.pickup_types,
                    (int) sizeof flags.pickup_types);
    flags.menu_style = KEYIX(LSK_MENUSTYLE, GS(g, "menuStyle"));
    flags.lootabc = zkey(LSK_LOOTABC, GS(g, "lootLetterStyle")) == 1;
    flags.runmode = KEYIX(LSK_RUNMODE, GS(g, "runDisplayMode"));
    read_direction_layout(GS(g, "directionKeyLayout"));
    s = GS(g, "menuInvertBehavior");
    iflags.menuinvertmode = !s ? 0
                            : !strcmp(s, "skip protected rows when selecting")
                              ? 1
                            : !strcmp(s, "never toggle protected rows") ? 2
                            : 0;
    s = GS(g, "previousMessageDisplay");
    iflags.prevmsg_window = !s ? 's'
                            : !strcmp(s, "combination") ? 'c'
                            : !strcmp(s, "full history") ? 'f'
                            : !strcmp(s, "reversed history") ? 'r' : 's';
    read_disclosure(J(g, "disclosurePolicy"));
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
    const char *k = GS(v, "kind");

    if (k && !strcmp(k, "level"))
        level_of(J(v, "level"), lev);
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
        const char *a = jstr(JA(order, k));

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
    struct jv *dgns = J(d, "dungeons"), *brs = J(d, "branches"),
              *sps = J(d, "specialLevels"), *a = J(d, "levelAnchors");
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
        struct jv *v = J(dgns, LSK_DUNGEON[i]);
        dungeon *dg = &svd.dungeons[i];

        if (!v->t)
            continue;
        dg->entry_lev = GI(v, "entryLevelNumber");
        dg->dunlev_ureached = GI(v, "reachedLevelNumber");
        dg->num_dunlevs = GI(v, "levelCount");
        dg->ledger_start = GI(v, "ledgerStart");
        dg->depth_start = GI(v, "depthStart");
        if (GS(v, "themedRooms"))
            Strcpy(dg->themerms, GS(v, "themedRooms"));
        else
            dg->themerms[0] = 0;
        read_themed_order(i, J(v, "themedRoomsAlignmentOrder"));
    }
    /* branches by id, chained in branchOrder */
    for (k = 0; k < jlen(J(d, "branchOrder")); k++) {
        long id = jid(JA(J(d, "branchOrder"), k));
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
        const char *s = GS(v, "endOrientation");

        if (!v->t)
            continue;
        read_branch_end(J(v, "endpointA"), &br->end1);
        read_branch_end(J(v, "endpointB"), &br->end2);
        br->end1_up = s && !strcmp(s, "endpoint A upward");
    }
    /* the special levels the record lists, in its order: init_dungeons()
       placed some by chance (the big room), so the chain is the record's */
    for (k = 0; k < jlen(J(d, "specialLevelOrder")); k++) {
        struct jv *v = J(sps, jstr(JA(J(d, "specialLevelOrder"), k)));
        const char *key = GS(v, "key"), *s;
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
        level_of(J(v, "level"), &sl->dlevel);
        sl->boneid = (s = GS(v, "bonesKey")) ? *s : 0;
        sl->rndlevs = GI(v, "variantCount");
        *stail = sl, stail = &sl->next;
    }
    while ((sl = svs.sp_levchn) != 0) /* not in this game */
        svs.sp_levchn = sl->next, free(sl);
    svs.sp_levchn = shead;
    for (i = 0; i < SIZE(anchors); i++)
        level_of(J(a, anchors[i].key), anchors[i].lev);
    if (J(d, "invocationPosition")->t == 'a') {
        svi.inv_pos.x = GX(d, "invocationPosition");
        svi.inv_pos.y = GY(d, "invocationPosition");
    }
}

/* The generated levels' bits (a part, VISITED) and the overview. */
static void
read_generated_levels(struct jv *gen)
{
    int i;

    for (i = 0; i < jlen(gen); i++) {
        struct jv *v = &gen->v[i];
        long l = jid(J(v, "level"));

        if (l <= 0 || l >= MAXLINFO)
            continue;
        if (GB(v, "visited"))
            svl.level_info[l].flags |= VISITED;
    }
}

/* ---- 11.2: knowledge ---------------------------------------------------------- */

static void
read_level_memory(struct jv *v)
{
    static const char *const msalign[] = { "", "chaotic", "neutral", "lawful" };
    mapseen *ms = (mapseen *) alloc(sizeof *ms), **tail;
    struct jv *f = J(v, "features"), *fl = J(v, "flags"), *rooms = J(v, "rooms");
    struct cemetery **ctail;
    const char *s;
    int i;

    (void) memset(ms, 0, sizeof *ms);
    level_of(J(v, "level"), &ms->lev);
    ms->feat.nfount = GI(f, "fountains");
    ms->feat.nsink = GI(f, "sinks");
    ms->feat.naltar = GI(f, "altars");
    ms->feat.nthrone = GI(f, "thrones");
    ms->feat.ngrave = GI(f, "graves");
    ms->feat.ntree = GI(f, "trees");
    ms->feat.water = GI(f, "water");
    ms->feat.lava = GI(f, "lava");
    ms->feat.ice = GI(f, "ice");
    ms->feat.nshop = GI(f, "shops");
    ms->feat.ntemple = GI(f, "temples");
    i = lsk(msalign, SIZE(msalign), GS(f, "altarAlignment"));
    ms->feat.msalign = i < 0 ? 0 : i;
    s = GS(f, "shopType");
    ms->feat.shoptype = !s ? 0 : !strcmp(s, "untended") ? SHOPBASE - 1
                        : KEYIX(LSK_ROOMTYPE, s);
    ms->flags.notreachable = GB(fl, "notReachable");
    ms->flags.forgot = GB(fl, "forgotten");
    ms->flags.knownbones = GB(fl, "knownBones");
    ms->flags.oracle = GB(fl, "oracle");
    ms->flags.sokosolved = GB(fl, "sokobanSolved");
    ms->flags.bigroom = GB(fl, "bigRoom");
    ms->flags.castle = GB(fl, "castle");
    ms->flags.castletune = GB(fl, "castleTuneKnown");
    ms->flags.valley = GB(fl, "valley");
    ms->flags.msanctum = GB(fl, "sanctum");
    ms->flags.ludios = GB(fl, "ludios");
    ms->flags.roguelevel = GB(fl, "rogueLevel");
    ms->flags.quest_summons = GB(fl, "questSummons");
    ms->flags.questing = GB(fl, "questing");
    ms->flags.vibrating_square = GB(fl, "vibratingSquare");
    if ((s = GS(v, "customName")) != 0) {
        ms->custom = dupstr(s);
        ms->custom_lth = (unsigned) strlen(s);
    }
    for (i = 0; i < jlen(rooms); i++) {
        struct jv *r = JA(rooms, i);
        long slot = jid(J(r, "room"));

        if (slot >= 0 && slot < SIZE(ms->msrooms)) {
            ms->msrooms[slot].seen = GB(r, "seen");
            ms->msrooms[slot].untended = GB(r, "untended");
        }
    }
    ctail = &ms->final_resting_place;
    for (i = 0; i < jlen(J(v, "finalRestingPlaces")); i++) {
        struct jv *r = JA(J(v, "finalRestingPlaces"), i);
        struct cemetery *c = (struct cemetery *) alloc(sizeof *c);

        (void) memset(c, 0, sizeof *c);
        Strcpy(c->who, (s = GS(r, "who")) ? s : "");
        Strcpy(c->how, (s = GS(r, "deathReason")) ? s : "");
        Strcpy(c->when, (s = GS(r, "deathDatetime")) ? s : "");
        c->frpx = GX(r, "position"), c->frpy = GY(r, "position");
        c->bonesknown = GB(r, "known");
        *ctail = c, ctail = &c->next;
    }
    if (J(v, "knownBranch")->t == 's') {
        branch *br;
        long id = jid(J(v, "knownBranch"));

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
    struct jv *disc = J(k, "objectDiscoveries"), *types = J(k, "objectTypeKnowledge"),
              *defs = J(overlays, "objectDefinitions"),
              *apps = J(overlays, "appearanceDefinitions"), *v;
    int i;
    mapseen *ms;

    /* the shuffled descriptions first (static overlays), then knowledge */
    for (i = 0; i < NUM_OBJECTS; i++) {
        struct objclass *oc = &objects[i];
        int src;

        v = J(OBJ_NAME(objects[i]) ? defs : apps, LSK_OBJECT[i] ? LSK_OBJECT[i] : "");
        if (!v->t)
            continue;
        src = J(v, "descriptionSource")->t == 's'
                  ? otyp_of(GS(v, "descriptionSource")) : i;
        oc->oc_descr_idx = src < 0 ? i : src;
        if ((src = KEYIX(LSK_COLOR, GS(v, "color"))) >= 0)
            oc->oc_color = src;
        if ((src = KEYIX(LSK_MATERIAL, GS(v, "material"))) >= 0)
            oc->oc_material = src;
        oc->oc_tough = GB(v, "tough");
        if (oc->oc_class == WAND_CLASS || oc->oc_class == SPBOOK_CLASS) {
            const char *dir = GS(v, "directionBehavior"); /* wand of nothing */

            if (dir && !strcmp(dir, "non-directional"))
                oc->oc_dir = NODIR;
            else if (dir && !strcmp(dir, "immediate"))
                oc->oc_dir = IMMEDIATE;
            else if (dir && !strcmp(dir, "ray"))
                oc->oc_dir = RAY;
        }
        if (J(v, "generationProbability")->t == 'n')
            oc->oc_prob = GI(v, "generationProbability");
    }
    /* disco[] keeps each class's discoveries in order from bases[class]
       (o_init.c discover_object()) */
    (void) memset(svd.disco, 0, sizeof svd.disco);
    for (i = 0; i < jlen(disc); i++) {
        int otyp = otyp_of(jstr(JA(disc, i))), d;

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
        if (!key || !(v = J(types, key))->t)
            continue;
        objects[i].oc_name_known = GB(v, "nameKnown");
        objects[i].oc_encountered = GB(v, "encountered");
        /* prices seen; null pairs are C's reversed unseen sentinel */
        objects[i].oc_sell_minseen = J(v, "sellPriceMinimumSeen")->t == 'z'
                                         ? 0UL - 1UL : (unsigned long) GL(v, "sellPriceMinimumSeen");
        objects[i].oc_sell_maxseen = J(v, "sellPriceMaximumSeen")->t == 'z'
                                         ? 0UL : (unsigned long) GL(v, "sellPriceMaximumSeen");
        objects[i].oc_buy_minseen = J(v, "buyPriceMinimumSeen")->t == 'z'
                                        ? 0UL - 1UL : (unsigned long) GL(v, "buyPriceMinimumSeen");
        objects[i].oc_buy_maxseen = J(v, "buyPriceMaximumSeen")->t == 'z'
                                        ? 0UL : (unsigned long) GL(v, "buyPriceMaximumSeen");
        free(objects[i].oc_uname), objects[i].oc_uname = 0;
        if ((s = GS(v, "userName")) != 0)
            objects[i].oc_uname = dupstr(s);
    }
    while ((ms = svm.mapseenchn) != 0) { /* the new game's own */
        svm.mapseenchn = ms->next;
        free(ms->custom), free(ms);
    }
    v = J(k, "levelOverview");
    for (i = 0; i < jlen(v); i++)
        read_level_memory(&v->v[i]);
    v = J(k, "eggKnowledge");
    for (i = 0; i < jlen(v); i++) {
        int mndx = mndx_of(v->keys[i]);

        if (mndx >= LOW_PM && jnum(&v->v[i]))
            svm.mvitals[mndx].mvflags |= MV_KNOWS_EGG;
    }
}

/* ---- 11.3: progress ------------------------------------------------------------ */

extern void ext_set_artifact_bits(int, const boolean *);   /* artifact.c */
extern void ext_set_oracles(const int *, int);              /* rumors.c */
extern void ext_set_artifact_discovered(int, int);

static void
read_progress(struct jv *p)
{
    struct jv *q = J(p, "quest"), *arts = J(p, "artifacts"),
              *vit = J(p, "monsterVitality"), *v, *k;
    static const char *const formats[] = { "killed by an", "killed by",
                                           "no prefix" };
    static const char *const bit_names[] = {
        "exists", "found", "gift", "wish", "named", "viaDip",
        "levelDefined", "bones", "randomlyGenerated"
    };
    struct kinfo **ktail;
    const char *s;
    int i, b;

    svq.quest_status.first_start = GB(q, "firstHomeReached");
    svq.quest_status.met_leader = GB(q, "metLeader");
    svq.quest_status.not_ready = GI(q, "readinessRejections");
    svq.quest_status.pissed_off = GB(q, "leaderAngry");
    svq.quest_status.got_quest = GB(q, "questAssigned");
    svq.quest_status.killed_leader = GB(q, "leaderKilled");
    svq.quest_status.first_locate = GB(q, "firstLocateReached");
    svq.quest_status.met_intermed = GB(q, "metIntermediary");
    svq.quest_status.got_final = GB(q, "finalQuestAssigned");
    svq.quest_status.made_goal = GI(q, "goalVisits");
    svq.quest_status.met_nemesis = GB(q, "metNemesis");
    svq.quest_status.killed_nemesis = GB(q, "nemesisKilled");
    svq.quest_status.in_battle = GB(q, "fightingNemesis");
    svq.quest_status.cheater = GB(q, "cheatingDetected");
    svq.quest_status.touched_artifact = GB(q, "touchedArtifact");
    svq.quest_status.offered_artifact = GB(q, "offeredArtifact");
    svq.quest_status.got_thanks = GB(q, "receivedThanks");
    svq.quest_status.ldrgend = lsk(LSK_GENDER, 4, GS(q, "leaderGender"));
    svq.quest_status.nemgend = lsk(LSK_GENDER, 4, GS(q, "nemesisGender"));
    svq.quest_status.godgend = lsk(LSK_GENDER, 4, GS(q, "deityGender"));
    svq.quest_status.leader_is_dead = GB(q, "leaderDead");
    svq.quest_status.leader_m_id = (unsigned) jid(J(q, "leader"));
    for (i = 0; i < jlen(arts); i++) {
        boolean bits[9];
        int a = artifact_of(arts->keys[i]);

        for (b = 0; b < 9; b++)
            bits[b] = GB(&arts->v[i], bit_names[b]);
        if (a > 0)
            ext_set_artifact_bits(a, bits);
    }
    v = J(p, "artifactDiscoveryOrder");
    for (i = 0; i < NROFARTIFACTS + EXT_MAX_ARTS; i++)
        ext_set_artifact_discovered(i, i < jlen(v) ? artifact_of(jstr(JA(v, i)))
                                                   : 0);
    for (i = 0; i < jlen(vit); i++) {
        int mndx = mndx_of(vit->keys[i]);
        struct mvitals *mv;

        if (mndx < LOW_PM)
            continue;
        mv = &svm.mvitals[mndx];
        v = &vit->v[i];
        mv->born = GI(v, "born");
        mv->died = GI(v, "died");
        mv->mvflags &= ~(G_GENOD | G_EXTINCT);
        if (GB(v, "genocided")) mv->mvflags |= G_GENOD;
        if (GB(v, "extinct")) mv->mvflags |= G_EXTINCT;
        mv->seen_close = GB(v, "seenClose");
        mv->photographed = GB(v, "photographed");
    }
    if ((s = GS(p, "castleTune")) != 0)
        Strcpy(svt.tune, s);
    /* the oracles still to tell, by their place in the oracle file */
    v = J(p, "remainingOracles");
    {
        int *idx = (int *) alloc((unsigned) (jlen(v) + 1) * sizeof (int));

        for (i = 0; i < jlen(v); i++) {
            const char *key = jstr(JA(v, i));

            idx[i] = !key ? -1 : !strcmp(key, "scornful oracle") ? 0
                     : !strncmp(key, "oracle ", 7) ? atoi(key + 7) : -1;
        }
        ext_set_oracles(idx, jlen(v));
        free(idx);
    }
    k = J(p, "immediateKiller");
    svk.killer.name[0] = 0;
    if (k->t == 'o') {
        svk.killer.format = lsk(formats, 3, GS(k, "format"));
        Strcpy(svk.killer.name, (s = GS(k, "name")) ? s : "");
    }
    ktail = &svk.killer.next;
    for (i = 0; i < jlen(J(p, "delayedKillers")); i++) {
        struct kinfo *ki = (struct kinfo *) alloc(sizeof *ki);

        k = JA(J(p, "delayedKillers"), i);
        (void) memset(ki, 0, sizeof *ki);
        ki->id = KEYIX(LSK_PROPERTY, GS(k, "property"));
        ki->format = lsk(formats, 3, GS(k, "format"));
        Strcpy(ki->name, (s = GS(k, "name")) ? s : "");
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
        struct jv *v = JA(fruits, i);
        const char *s = GS(v, "name");

        f = (struct fruit *) alloc(sizeof *f);
        (void) memset(f, 0, sizeof *f);
        f->fid = (int) jid(J(v, "id"));
        Strcpy(f->fname, s ? s : "");
        *tail = f, tail = &f->nextf;
    }
}

/* ---- 12.1: command context ------------------------------------------------ */

/* the function statics a record carries (livesnap.c keeps them) */
extern long ext_ate_brains, ext_pickmovetime, ext_msgmv, ext_do_not_annoy;
extern unsigned ext_save_hs;
extern boolean ext_saved_hs, ext_clockwise, ext_whatdoes_once;
extern int ext_mvl_change;
extern void ext_wish_history_put(const char *);   /* zap.c */

static unsigned
oid_of(struct jv *v)
{
    return (unsigned) jid(v);
}

static void
read_command_context(struct jv *c)
{
    struct context_info *x = &svc.context;
    struct jv *v;
    const char *s;
    int i;

    x->no_of_wizards = GI(c, "wizardCount");
    x->run = (int) lskv(LSK_RUN, GS(c, "runMode"), 0);
    x->startingpet_mid = oid_of(J(c, "startingPet"));
    x->startingpet_typ = J(c, "startingPetSpecies")->t == 's'
                             ? mndx_of(GS(c, "startingPetSpecies")) : NON_PM;
    x->current_fruit = (int) jid(J(c, "currentFruit"));
    x->mysteryforce = GI(c, "mysteriousForceCounter");
    x->rndencode = GI(c, "randomizedEscapeIntroducer");
    x->warnlevel = GI(c, "warningLevel");
    x->next_attrib_check = GL(c, "nextAttributeCheckMove");
    x->seer_turn = GL(c, "nextClairvoyanceMove");
    x->snickersnee_turn = GL(c, "lastSnickersneeMove");
    x->stethoscope_seq = GL(c, "lastStethoscopeMove");
    gm.mkot_trap_warn_count = GI(c, "makeObjectTrapWarningCount");
    x->travel = GB(c, "travel");
    x->travel1 = GB(c, "firstTravelStep");
    x->forcefight = GB(c, "forceFight");
    x->nopick = GB(c, "suppressPickup");
    x->made_amulet = GB(c, "madeAmulet");
    x->mon_moving = GB(c, "monstersMoving");
    x->mv = GB(c, "movementInProgress");
    x->bypasses = GB(c, "objectBypassesPresent");
    x->door_opened = GB(c, "doorOpenedThisMonsterTurn");
    x->resume_wish = GB(c, "resumeWish");
    x->tips = GL(c, "tipsShown");
    Strcpy(x->jingle, (s = GS(c, "jingle")) ? s : "");
    v = J(c, "digging");
    x->digging.effort = GI(v, "effort");
    level_of(J(v, "level"), &x->digging.level);
    x->digging.pos.x = GX(v, "position"), x->digging.pos.y = GY(v, "position");
    x->digging.lastdigtime = GL(v, "lastDigMove");
    x->digging.down = GB(v, "down");
    x->digging.chew = GB(v, "chewing");
    x->digging.warned = GB(v, "warned");
    x->digging.quiet = GB(v, "quiet");
    v = J(c, "lockAttempt");
    (void) memset(&gx.xlock, 0, sizeof gx.xlock);
    if (v->t == 'o') {
        struct jv *m = J(v, "method");

        gx.xlock.usedtime = GI(v, "usedTurns");
        gx.xlock.chance = GI(v, "successChance");
        gx.xlock.magic_key = GB(v, "magicKey");
        s = GS(m, GS(m, "force") ? "force" : "tool");
        gx.xlock.picktyp = !s ? 0 : !strcmp(s, "skeleton key") ? SKELETON_KEY
                           : !strcmp(s, "lock pick") ? LOCK_PICK
                           : !strcmp(s, "credit card") ? CREDIT_CARD
                           : !strcmp(s, "blade") ? 1 : 0;
        gx.xlock.box = OBJ_BY_ID(jid(J(v, "box")));
        if (J(v, "door")->t == 'a')
            gx.xlock.door = &levl[GX(v, "door")][GY(v, "door")];
    }
    v = J(c, "tin");
    x->tin.tin = OBJ_BY_ID(jid(J(v, "object")));
    x->tin.usedtime = GI(v, "usedTurns");
    x->tin.reqtime = GI(v, "requiredTurns");
    v = J(c, "spellbook");
    x->spbook.book = OBJ_BY_ID(jid(J(v, "object")));
    x->spbook.delay = GI(v, "remainingDelay");
    v = J(c, "takeoff");
    x->takeoff.mask = GL(v, "remainingMask");
    x->takeoff.what = GL(v, "currentMask");
    x->takeoff.delay = GI(v, "remainingDelay");
    x->takeoff.cancelled_don = GB(v, "cancelledPuttingOn");
    Strcpy(x->takeoff.disrobing, (s = GS(v, "verb")) ? s : "");
    v = J(c, "meal");
    x->victual.piece = OBJ_BY_ID(jid(J(v, "object")));
    x->victual.usedtime = GI(v, "usedTurns");
    x->victual.reqtime = GI(v, "requiredTurns");
    x->victual.nmod = GI(v, "nutritionPerTurnCode");
    x->victual.canchoke = GB(v, "couldChoke");
    x->victual.fullwarn = GB(v, "fullWarningGiven");
    x->victual.eating = GB(v, "eating");
    x->victual.doreset = GB(v, "resetAtTurnEnd");
    v = J(c, "engraving");
    Strcpy(x->engraving.text, (s = GS(v, "text")) ? s : "");
    i = GI(v, "nextCharacterIndex");
    x->engraving.nextc = i ? x->engraving.text + i : (char *) 0;
    x->engraving.stylus = OBJ_BY_ID(jid(J(v, "stylus")));
    if (!x->engraving.stylus && *x->engraving.text)
        x->engraving.stylus = &hands_obj;   /* engraving with a finger */
    {
        static const char *const types[] = { "", "dust", "engraving", "burn",
                                             "mark", "blood", "headstone" };

        i = lsk(types, SIZE(types), GS(v, "type"));
        x->engraving.type = i < 0 ? 0 : i;
    }
    x->engraving.pos.x = GX(v, "position"), x->engraving.pos.y = GY(v, "position");
    x->engraving.actionct = GI(v, "actionCount");
    v = J(c, "warningTarget");
    x->warntype.obj = x->warntype.polyd = 0;
    for (i = 0; i < jlen(J(v, "objectTraits")); i++)
        x->warntype.obj |= (unsigned long) lskv(LSK_MIGR_TRAIT,
                                                jstr(JA(J(v, "objectTraits"), i)), 0);
    for (i = 0; i < jlen(J(v, "polymorphedTraits")); i++)
        x->warntype.polyd |= (unsigned long) lskv(LSK_MIGR_TRAIT,
                                       jstr(JA(J(v, "polymorphedTraits"), i)), 0);
    x->warntype.speciesidx = J(v, "species")->t == 's'
                                 ? mndx_of(GS(v, "species")) : NON_PM;
    x->warntype.species = ismnum(x->warntype.speciesidx)
                              ? &mons[x->warntype.speciesidx] : 0;
    x->polearm.hitmon = MON_BY_ID(jid(J(J(c, "polearm"), "lastTarget")));
    v = J(c, "splitObjects");
    x->objsplit.parent_oid = oid_of(J(v, "parent"));
    x->objsplit.child_oid = oid_of(J(v, "child"));
    v = J(c, "tribute");
    x->tribute.enabled = GB(v, "enabled");
    x->tribute.bookstock = GB(v, "bookStocked");
    x->tribute.Deathnotice = GB(v, "deathNoticed");
    v = J(c, "novel");
    x->novel.id = oid_of(J(v, "object"));
    x->novel.count = GI(v, "passageCount");
    for (i = 0; i < x->novel.count && i < 30; i++)
        x->novel.pasg[i] = (xint8) jnum(JA(J(v, "passageIndices"), i));
    v = J(c, "achievementTracking");
    x->achieveo.mines_prize_oid = oid_of(J(v, "minesPrize"));
    x->achieveo.mines_prize_otyp = otyp_of(GS(v, "minesPrizeType"));
    x->achieveo.soko_prize_oid = oid_of(J(v, "sokobanPrize"));
    x->achieveo.soko_prize_otyp = otyp_of(GS(v, "sokobanPrizeType"));
    x->achieveo.castle_prize_old = oid_of(J(v, "castlePrize"));
    x->achieveo.castle_prize_otyp = otyp_of(GS(v, "castlePrizeType"));
    x->achieveo.minetn_reached = GB(v, "minetownReached");
    v = J(c, "lifeLists");
    x->lifelist.total_seen_upclose = GL(v, "seenUpClose");
    x->lifelist.total_photographed = GL(v, "photographed");

    gb.bldrpush_oid = oid_of(J(c, "lastPushedBoulder"));
    gb.bldrpushtime = GL(c, "lastBoulderPushMessageMove");
    gn.noisetime = GL(c, "lastMonsterCombatNoiseMove");
    gf.far_noise = GB(c, "lastMonsterCombatNoiseWasFar");
    gw.wailmsg = GL(c, "lastWarningWailMove");
    gf.followmsg = GL(c, "lastShopkeeperFollowMessageMove");
    gb.bhitpos.x = GX(c, "lastHitPosition"), gb.bhitpos.y = GY(c, "lastHitPosition");
    gd.disintegested = GB(c, "lastMonsterCorpseDestroyed");
    ext_saved_hs = J(c, "savedMealHungerCategory")->t == 's';
    ext_save_hs = ext_saved_hs ? hunger_of(GS(c, "savedMealHungerCategory")) : 0;
    ext_pickmovetime = GL(c, "lastShopkeeperPickComplaintMove");
    iflags.defer_decor = GB(c, "deferredDecorPending");
    go.oldcap = KEYIX(LSK_BURDEN, GS(c, "lastReportedBurden"));
    if (go.oldcap < 0)
        go.oldcap = 0;
    gl.lastinvnr = GI(c, "inventoryLetterCursor");
    if (J(c, "rememberedTravelTarget")->t == 'a') {
        iflags.travelcc.x = GX(c, "rememberedTravelTarget");
        iflags.travelcc.y = GY(c, "rememberedTravelTarget");
    }
    gd.did_nothing_flag = GI(c, "unsafeWaitWarningCount");
    ga.already_found_flag = GI(c, "unsafeSearchWarningCount");

    /* align_shift()'s monster weighting cache (makemon.c) */
    {
        extern long ext_align_oldmoves;
        extern s_level *ext_align_lev;
        d_level lev;

        ext_align_oldmoves = GL(c, "monsterAlignmentCacheMove");
        level_of(J(c, "monsterAlignmentCacheSpecialLevel"), &lev);
        ext_align_lev = lev.dlevel ? Is_special(&lev) : (s_level *) 0;
    }

    /* the command a repeat (^A) replays */
    cmdq_clear(CQ_REPEAT);
    v = J(c, "repeatCommand");
    for (i = 0; i < jlen(v); i++) {
        struct jv *q = JA(v, i);
        const char *k = GS(q, "kind");

        if (!k)
            continue;
        if (!strcmp(k, "key")) {
            cmdq_add_key(CQ_REPEAT, (s = GS(q, "character")) ? *s : 0);
        } else if (!strcmp(k, "command")) {
            const struct ext_func_tab *ec;

            for (ec = extcmdlist; ec->ef_txt; ec++)
                if ((s = GS(q, "command")) && !strcmp(ec->ef_txt, s)) {
                    cmdq_add_ec(CQ_REPEAT, ec->ef_funct);
                    break;
                }
        } else if (!strcmp(k, "direction")) {
            struct jv *d = J(q, "direction");

            cmdq_add_dir(CQ_REPEAT, GI(d, "dx"), GI(d, "dy"), GI(d, "dz"));
        } else if (!strcmp(k, "user input")) {
            cmdq_add_userinput(CQ_REPEAT);
        } else if (!strcmp(k, "integer")) {
            cmdq_add_int(CQ_REPEAT, GI(q, "value"));
        }
    }
}

/* ---- 12.2: history ---------------------------------------------------------- */

extern void ext_restore_message_history(const char *const *, const long *, int,
                                        boolean, int);    /* topl.c */
extern void ext_set_toplines_move(long);

static void
read_history(struct jv *h)
{
    static const char *const kinds[] = {
        "none", "one item here", "tower of flame", "caught in explosion",
        "enveloped in gas", "object glows", "object name only",
        "okay do not die", "back on ground", "growl", "hide under",
        "monster removes item", "not a specific message"
    };
    struct jv *msgs = J(h, "messages"), *pend = J(h, "pendingMessage"),
              *log = J(h, "gameLog"), *v;
    const char **texts;
    long *moves;
    const char *s;
    int i, n = jlen(msgs), k;

    texts = (const char **) alloc((n + 1) * sizeof *texts);
    moves = (long *) alloc((n + 1) * sizeof *moves);
    for (i = 0; i < n; i++) {
        v = JA(msgs, i);
        texts[i] = (s = GS(v, "text")) ? s : "";
        moves[i] = J(v, "move")->t == 'z' ? -1L : GL(v, "move");
    }
    ext_restore_message_history(texts, moves, n, GB(h, "oldestAtNextWrite"),
                                GI(h, "messageRecallOffset"));
    free(texts), free(moves);
    gt.toplines[0] = 0;
    if (pend->t == 'o') {
        Strcpy(gt.toplines, (s = GS(pend, "text")) ? s : "");
        ext_set_toplines_move(J(pend, "move")->t == 'z' ? -1L
                                                       : GL(pend, "move"));
    }
    Strcpy(gp.prevmsg, (s = GS(h, "repeatSuppressionMessage")) ? s : "");
    i = lsk(kinds, SIZE(kinds), GS(h, "lastMessageKind"));
    iflags.last_msg = i < 0 ? PLNMSG_UNKNOWN : i;
    gl.last_hider = oid_of(J(h, "lastHidingMonster"));
    ext_whatdoes_once = GB(h, "whatDoesIntroShown");
    if (GB(h, "versionInformationInitialized"))
        (void) get_lua_version();
    gs.simple_options_help = GB(h, "simpleOptionsHelpEnabled");
    gw.warn_obj_cnt = GI(h, "warningArtifactVisibleMonsterCount");
    ga.A_first_hint = GI(h, "autoSelectHintWithoutConfirmationCount");
    ga.A_second_hint = GI(h, "autoSelectHintWithConfirmationCount");
    ext_do_not_annoy = GL(h, "returningWeaponMessageCooldownMove");
    ext_msgmv = GL(h, "elementalSiegeMessageCooldownMove");
    ext_clockwise = (s = GS(h, "nextCleaverSweepDirection"))
                    && !strcmp(s, "clockwise");
    s = GS(h, "pendingDelayedShapeChange");
    ext_mvl_change = !s ? 0 : !strcmp(s, "polymorph") ? 1
                     : !strcmp(s, "lycanthropy") ? 2 : 0;
    ext_ate_brains = GL(h, "lastCannibalismCheckMove");
    i = KEYIX(LSK_TERRAIN, GS(h, "lastMentionedDecor"));
    iflags.prev_decor = i < 0 ? STONE : i;
    for (i = 0; i < jlen(log); i++) {
        long fl = 0;

        v = JA(log, i);
        for (k = 0; k < jlen(J(v, "attributes")); k++)
            fl |= lskv(LSK_GAMELOG, jstr(JA(J(v, "attributes"), k)), 0);
        gamelog_add(fl, GL(v, "move"), (s = GS(v, "text")) ? s : "");
    }
    for (i = 0; i < jlen(J(h, "wishHistory")); i++)
        ext_wish_history_put(jstr(JA(J(h, "wishHistory"), i)));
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
        struct jv *r = J(timers, jstr(JA(queue, i)) ? jstr(JA(queue, i)) : "");
        struct jv *t = J(r, "target");
        timer_element *te;
        anything arg;
        short kind;

        if (taken[i] || !r->t)
            continue;
        kind = (short) lskv(LSK_TIMERKIND, GS(r, "kind"), TIMER_OBJECT);
        arg = cg.zeroany;
        if (kind == TIMER_OBJECT) {
            if (!(arg.a_obj = OBJ_BY_ID(jid(t))))
                continue;
        } else {
            const char *at = GS(t, "level");

            if (!at || !level || strcmp(at, level))
                continue;
            arg.a_long = ((long) GX(t, "position") << 16) | GY(t, "position");
        }
        te = (timer_element *) alloc(sizeof *te);
        (void) memset(te, 0, sizeof *te);
        te->tid = (unsigned long) jid(J(r, "id"));
        te->timeout = GL(r, "deadline");
        te->kind = kind;
        te->func_index = KEYIX(LSK_TIMER_ACTION, GS(r, "action"));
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
    struct jv *t = J(p, "migrationTraits");
    d_level to, from;
    long mask;
    int i;

    level_of(J(p, "destination"), &to);
    level_of(J(p, "migrationOrigin"), &from);
    o->ox = to.dnum, o->oy = to.dlevel;
    o->omigr_from_dnum = from.dnum, o->omigr_from_dlevel = from.dlevel;
    mask = KEYIX(LSK_MIGR_ARRIVAL, GS(p, "arrival"));
    if (mask < 0)
        mask = 0;
    if (GB(p, "doNotBreak")) mask |= MIGR_NOBREAK;
    if (GB(p, "doNotScatter")) mask |= MIGR_NOSCATTER;
    if (GB(p, "toSpecies")) mask |= MIGR_TO_SPECIES;
    if (GB(p, "leftovers")) mask |= MIGR_LEFTOVERS;
    o->owornmask = mask;
    if (mask & MIGR_TO_SPECIES) {
        o->corpsenm = 0;
        for (i = 0; i < jlen(t); i++)
            o->corpsenm |= (int) lskv(LSK_MIGR_TRAIT, jstr(JA(t, i)), 0);
    }
}

static void
read_global_entities(struct jv *g)
{
    struct jv *ents = J(g, "entities"), *ord = J(g, "ordering"),
              *objs = J(ents, "objects");
    struct monst *m, **mtail = &gm.migrating_mons;
    struct obj *o;
    int i;

    read_objects(objs);
    read_monsters(J(ents, "monsters"));
    gi.invent = chain_objects(J(J(g, "hero"), "inventory"), OBJ_INVENT,
                              (struct monst *) 0, (struct obj *) 0);
    gm.migrating_objs = chain_objects(J(ord, "migratingObjects"), OBJ_MIGRATING,
                                      (struct monst *) 0, (struct obj *) 0);
    for (o = gm.migrating_objs; o; o = o->nobj)
        read_migration(o, J(entry(objs, "object", o->o_id), "placement"));
    for (i = 0; i < jlen(J(ord, "migratingMonsters")); i++) {
        if (!(m = MON_BY_ID(jid(JA(J(ord, "migratingMonsters"), i)))))
            continue;
        m->nmon = 0;
        *mtail = m, mtail = &m->nmon;
    }
}

/* ---- the bundle ------------------------------------------------------------- */

extern void ext_livesnap_capture_level(long);           /* livesnap.c */
extern void ext_livesnap_shift_pet_times(long);         /* livesnap.c */
extern void ext_quest_text_load(void);                  /* questpgr.c */
extern void ext_show_message(const char *, boolean);   /* topl.c */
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
    struct jv *p = J(entry(J(J(g, "entities"), "objects"), "object", oid),
                     "placement");
    const char *ref = jstr(J(J(p, "shopkeeper"), "$ref"));

    return (ref && !strncmp(ref, "level:", 6)) ? atoi(ref + 6) : 0;
}

/* 10.2: the bill objects a level keeps, in their batch's order */
static struct obj *
level_bills(struct jv *g, int ledger)
{
    struct jv *ids = J(J(g, "ordering"), "billObjects");
    struct obj *head = 0, **tail = &head, *o;
    int i;

    for (i = 0; i < jlen(ids); i++) {
        long oid = jid(JA(ids, i));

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
        const char *ref = jstr(J(JA(refs, i), "$ref")), *id;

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
        long id = jid(JA(queue, i));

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
ext_livesnap_import_begin(void)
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
    read_player(J(J(J(J(&rec, "game"), "parts"), "global"), "player"));
    return TRUE;
}

boolean
ext_livesnap_pending(void)
{
    return pending;
}

/* Rebuild the game of the record (see the top of this file). */
void
ext_livesnap_import(void)
{
    struct jv *game = J(&rec, "game"), *parts = J(game, "parts"),
              *man = J(game, "manifest"), *g = J(parts, "global"),
              *levels = J(man, "levels"),
              *timers = J(J(g, "entities"), "timers"),
              *queue = J(J(g, "scheduler"), "timerQueue"),
              *pres = J(parts, "presentation"), *cur, *mw;
    const char *curid = GS(man, "currentLevel");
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
    read_character(J(g, "player"), J(g, "gameplayFlags"));
    role_init();
    init_dungeons();
    init_artifacts();
    u_init_misc();
    read_player(J(g, "player"));
    l_nhcore_init();
    reset_glyphmap(gm_newgame);

    /* 2. the global part */
    read_identity(J(g, "identity"));
    svm.moves = GL(J(g, "time"), "moves");
    ubirthday = utc_time(GS(J(g, "time"), "birthDatetime"));
    urealtime.realtime = GL(J(g, "time"), "realTimeSeconds");
    urealtime.start_timing = getnow(); /* as restgamestate() does */
    read_gameplay_flags(J(g, "gameplayFlags"));
    read_dungeon_state(J(g, "dungeon"));
    read_generated_levels(J(J(g, "dungeon"), "generatedLevels"));
    read_knowledge(J(g, "knowledge"), J(g, "staticOverlays"));
    read_fruits(J(J(g, "staticOverlays"), "fruits"));
    read_progress(J(g, "progress"));
    read_hero(J(g, "hero"));
    /* as restore.c: the base form first (set_uasmon() copies it to
       u.mcham), and the movement left as saved (set_mon_data() would
       prorate it from the role's form to a slower one) */
    gy.youmonst.cham = u.mcham;
    movement = u.umovement;
    set_uasmon();
    u.umovement = movement;
    read_global_entities(g);
    read_history(J(g, "history"));
    iflags.undo = GB(J(&rec, "settings"), "historyEnabled");
    if (GB(J(J(g, "scriptState"), "data"), "questTextLoaded"))
        ext_quest_text_load();
    here = u.uz;

    /* 3. the other levels, each built and written to its level file */
    program_state.restoring = REST_LEVELS;
    for (i = 0; i < jlen(levels); i++) {
        struct jv *ref = JA(levels, i), *L;
        const char *id = GS(ref, "levelId");
        int ledger = (int) jid(J(ref, "levelId")), mark = nobjs,
            mmark = nmons;
        NHFILE *nhfp;

        if (!id || (curid && !strcmp(id, curid)) || ledger <= 0
            || ledger >= MAXLINFO)
            continue;
        L = J(parts, id);
        level_of(J(ref, "levelId"), &u.uz);
        read_level(L);
        read_map_descriptions(J(L, "extensions"));
        read_timers(timers, queue, taken, id);
        gb.billobjs = level_bills(g, ledger);
        svo.omoves = GL(L, "lastActiveMove");
        ext_livesnap_capture_level(svo.omoves); /* as a restore keeps it */
        /* as the move the level was left at, once savelev makes them
           relative to this one */
        ext_livesnap_shift_pet_times(svm.moves - svo.omoves);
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
    cur = J(parts, curid ? curid : "");
    read_level(cur);
    read_map_descriptions(J(cur, "extensions"));
    gb.billobjs = level_bills(g, ledger_no(&u.uz));
    read_timers(timers, queue, taken, curid);
    order_timers(queue);
    read_light_sources(J(J(g, "entities"), "lightSources"),
                       J(J(g, "ordering"), "lightSources"));
    order_lights(J(J(g, "ordering"), "lightSources"));
    link_hero(J(g, "hero"));
    if (u.usteed && svl.level.monsters[u.usteed->mx][u.usteed->my] == u.usteed)
        svl.level.monsters[u.usteed->mx][u.usteed->my] = 0;
    read_command_context(J(g, "commandContext"));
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
    read_drawn_glyphs(J(pres, "drawnGlyphs"));
    disp.botlx = TRUE;
    bot();
    read_status_time(J(pres, "statusTimeShown"));
    mw = J(pres, "messageWindow");
    ext_show_message(jstr(JA(J(mw, "currentMessages"), 0)),
                     GB(mw, "requiresAcknowledgement"));
    curs_on_u();

    /* 5. the PRNG states, last: nothing above counts */
    read_rng_stream(J(J(g, "rng"), "core"), ext_rng_context(0));
    read_rng_stream(J(J(g, "rng"), "display"), ext_rng_context(1));
}
