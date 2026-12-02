/* livesnap.h — what wasm/livesnap.c and wasm/livesnap-import.c share. */

#ifndef LIVESNAP_H
#define LIVESNAP_H

/* A level the hero has left, as a record shows it: its LevelDocument and
   the batches of its own that the global part lists after the live ones
   (FIELDS.md 10.2, 10.3), each as JSON text.  They are written when the
   level's file is (goto_level(), or a restore splitting a save file), and
   every export repeats them until the hero comes back. */
struct stored_level {
    int ledger;
    char *doc;          /* its LevelDocument */
    char *room_order;   /* its roomOrder array */
    char *timers;       /* its timers' entries:  "timer:N": {...}, ... */
    char *timer_ids;    /* their queue order:    "timer:N", ... */
    char *light_refs;   /* its light sources, in light order: refs */
    char *bills;        /* its shop-bill objects' entries */
    char *bill_ids;     /* their order */
};
extern struct stored_level stored[MAXLINFO];

#endif /* LIVESNAP_H */
