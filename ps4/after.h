/*
 * What to do when the queue is finished: the choice, its file and its words.
 * The queue decides when (engine.c in P5F, main.c in P2PS), the console does
 * it (power.h). The same file is in P2PS and P5F.
 */
#ifndef AFTER_H
#define AFTER_H

#include <stddef.h>

/* The web page has the same numbers. */
enum {
    AFTER_NOTHING,
    AFTER_EXIT,      /* close the app */
    AFTER_REST,
    AFTER_OFF,
    AFTER_RESTART,
    AFTER_APP,       /* start an installed app or game */
    AFTER_ITEM,      /* start what an item of the queue installs */
    AFTER_COUNT
};

#ifndef AFTER_DELAY
#define AFTER_DELAY 30   /* seconds in which it can still be stopped */
#endif

typedef struct {
    int action;
    int item;            /* AFTER_ITEM: its id in the queue; 0 when it left */
    char title_id[10];   /* what to start; "" until the item is installed */
    char name[160];      /* of that, for people */
    char remote[1024];   /* AFTER_ITEM: the item's path */
} after_choice;

/* "Turn off", "Launch Some Game". */
void after_label(const after_choice *c, const char *app, char *out, size_t n);
/* "The PS5 turns off", "Some Game starts". */
void after_sentence(const after_choice *c, const char *app, const char *console,
                    char *out, size_t n);

/* Like CUSA00001. */
int after_good_title(const char *id);
/* Copy a name without line breaks and tabs. */
void after_set_name(after_choice *c, const char *name);

/* Keep it for the next start. */
void after_save(const char *path, const after_choice *c);
void after_load(const char *path, after_choice *c);

#endif
