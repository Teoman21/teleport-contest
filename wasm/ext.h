/* ext.h — what NetHack's own files call in the extension host (ext.c).
 * Included from hack.h in the JavaScript build only. */
#ifndef EXT_H
#define EXT_H

#define EXT_NMONS ext_nmons /* module monster types in this game */

/* hook answers */
#define EXT_PASS     0
#define EXT_TRUE     1
#define EXT_FALSE    2
#define EXT_HANDLED  3
#define EXT_USED_UP  4
#define EXT_STRING   5

extern int ext_selector_armed;
extern boolean ext_loaded, ext_cmd_handled;
extern int ext_nobjs, ext_nmons, ext_narts, ext_ndescs;
extern struct obj *ext_last_obj;
extern struct monst *ext_last_mon;

extern int ext_configured(void);
extern int ext_selector(void);
extern char *ext_version_line(void);
extern void ext_load_modules(void);
extern int ext_object_by_id(const char *);
extern int ext_monster_by_id(const char *);
extern int ext_glyph_mon(int);
extern int ext_glyph_obj(int);
extern boolean ext_branch_active(void);
extern void ext_rewrite_dungeon(struct lua_State *);
extern boolean ext_build_level(struct lua_State *, const char *);
extern int ext_level_index(d_level *);
extern const char *ext_level_id(d_level *);
extern const char *ext_dname(int);
extern const char *ext_dname_noun(int);
extern const char *ext_proto_name(const char *);
extern boolean ext_float_at(coordxy, coordxy);
extern void ext_clear_reflections(void);
extern int ext_add_artilist(short, const char *, long);
extern char ext_typ2chr(schar);
extern void ext_desc_glyphinfo(coordxy, coordxy, int, glyph_info *);
extern const char *ext_desc_text(coordxy, coordxy);

extern int ext_hook_cmd_before(const char *);
extern int ext_hook_move(const char *, coordxy, coordxy);
extern int ext_hook_hero_climb(void);
extern void ext_hook_level_leave(void);
extern void ext_hook_level_travel(d_level *, boolean);
extern void ext_hook_end_turn(void);

#endif /* EXT_H */
