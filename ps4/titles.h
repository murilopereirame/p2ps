/*
 * The apps and games that are installed on the console, from the folders
 * where it keeps their names. Only POSIX. The same file is in P2PS and P5F.
 */
#ifndef TITLES_H
#define TITLES_H

typedef struct {
    char id[10];      /* CUSA00001 */
    char name[160];   /* its id if it has no name */
} title;

/* All of them, by name; free() the list. Returns how many, or -1 when the
 * console does not let us look. own: the title id of this app, or NULL. */
int titles_read(title **out, const char *own);

#endif
