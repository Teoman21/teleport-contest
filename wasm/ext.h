/* ext.h — what NetHack's own files call in the extension host (ext.c).
 * Included from hack.h in the JavaScript build only. */
#ifndef EXT_H
#define EXT_H

#define EXT_NMONS ext_nmons /* module monster types in this game */
#define EXT_NOBJS ext_nobjs /* module object types in this game */

/* hook answers */
#define EXT_PASS     0
#define EXT_TRUE     1
#define EXT_FALSE    2
#define EXT_HANDLED  3
#define EXT_USED_UP  4
#define EXT_STRING   5

extern int ext_selector_armed;
extern boolean ext_loaded, ext_cmd_handled, ext_exiting;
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
extern void ext_name_branch(void);
extern const char *ext_branch_noun(void);
extern const char *ext_branch_title(void);
extern const char *ext_rules_name(void);    /* insight.c show_conduct() */
extern char *ext_kept_conducts(void);
extern boolean ext_level_solved(d_level *, boolean); /* dungeon.c overview */
extern boolean ext_water_name(coordxy, coordxy, char *); /* waterbody_name */
extern int ext_notice_count(void);          /* pager.c dohelp() */
extern char *ext_notice_title(int, char *);
extern void ext_show_notice(int);
extern void ext_history_answer(char);  /* topl.c */
extern const char *ext_proto_name(const char *);
extern boolean ext_float_at(coordxy, coordxy);
extern void ext_clear_reflections(void);
extern void ext_refresh_reflections(void);
extern int ext_add_artilist(short, const char *, long);
extern char ext_typ2chr(schar);
extern void ext_artifact_keep(int);
extern boolean ext_artifact_kept(int);
extern boolean ext_land_by_teleds, ext_landed;
extern void ext_transfer_landing(void);
extern void ext_desc_glyphinfo(coordxy, coordxy, int, glyph_info *);
extern const char *ext_desc_text(coordxy, coordxy);

extern int ext_hook_cmd_before(const char *);
extern int ext_hook_move(const char *, coordxy, coordxy);
extern int ext_hook_hero_climb(void);
extern void ext_hook_level_leave(void);
extern void ext_hook_level_travel(d_level *, boolean);
extern void ext_hook_end_turn(void);
extern void ext_door_mark(coordxy, coordxy, const char *, const char *);
extern const char *ext_door_line(const char *, char *); /* pline.c */
/* A door line (API.md door_message): `call` is NetHack's own code that
   prints it, and the listeners may reword the line it prints. */
#define DOOR_MSG(x, y, action, command, call) do {                \
        ext_door_mark((x), (y), (action), (command));              \
        call;                                                      \
        ext_door_mark(0, 0, (const char *) 0, (const char *) 0);   \
    } while (0)
extern int ext_hook_attack_monster(struct monst *, const char *);
extern int ext_hook_hero_attack(struct monst *, const char *);
extern int ext_hook_monster_lifesave(struct monst *);
extern void ext_hook_monster_killed(struct monst *, const char *);
extern int ext_hook_chat(struct monst *);
extern int ext_hook_monster_action(struct monst *, const char *);
extern int ext_hook_monster_attack_hero(struct monst *, int);
extern int ext_hook_object_used(struct obj *, const char *);
extern int ext_hook_pick_lock(struct obj *, struct obj *, coordxy, coordxy);
extern void ext_hook_pickup(struct obj *, long);
extern boolean ext_module_object(struct obj *);
extern boolean ext_invokable(struct obj *);
extern const char *ext_fixed(struct obj *);
extern boolean ext_holds_nothing(struct obj *);
extern boolean ext_box_otyp(int);
extern int ext_like_otyp(int);
extern const char *ext_killer(struct permonst *);
extern boolean ext_artifact_identified(int);
extern void ext_monster_color(coordxy, coordxy, int, glyph_info *);
extern const char *ext_magic_kind(int);
extern boolean ext_ray_refused(struct monst *, int);
extern int ext_monster_before(struct monst *);
extern void ext_monster_after(struct monst *);
extern void ext_save(NHFILE *), ext_restore(NHFILE *);
extern void ext_restore_reflections(void);
extern void ext_livesnap_leave_level(void); /* livesnap.c */
extern void ext_livesnap_restored_level(xint8);
/* Livesnap import (livesnap-import.c) and resuming (allmain.c) */
extern boolean ext_livesnap_import_begin(void), ext_livesnap_pending(void);
extern void ext_livesnap_import(void);
extern boolean ext_resume_command;
extern void ext_moveloop_resumed(void);

#endif /* EXT_H */
