/*
 * What the files and folders on the screen are: the name, version and cover
 * of a package, what a folder holds. A thread of its own reads that from the
 * server, one thing at a time, and keeps covers on the disk for next time.
 *
 * Only p2f-lib and POSIX, no console code. The same file is in P2PS and P5F.
 */
#ifndef META_H
#define META_H

#include <stdint.h>

#include "p2f.h"
#include "pkg.h"

#define META_BIG   280   /* cover sizes, in pixels */
#define META_SMALL 64
#define META_MAX_WANT 16

enum {
    META_LOADING,    /* asked for, nothing known yet */
    META_PREPARING,  /* the server reads the whole file first; asked again later */
    META_READY,
    META_FAILED      /* error says why */
};

typedef struct {
    int state;
    int is_dir;
    char error[160];
    /* A folder: what is directly in it. */
    int packages, folders, files;
    uint64_t bytes;
    /* A package. */
    pkg_info pkg;
    pkg_about about;
    char title_id[10];
    int has_cover;
    uint32_t *big, *small;   /* 0xRRGGBB */
} meta;

typedef struct {
    char path[1024];
    int64_t size;            /* -1: a folder */
} meta_ref;

/* Start the thread. Covers are kept in the folder cache_dir. */
void meta_start(p2f_client *(*new_client)(void), const char *cache_dir);

/*
 * Say what is on the screen now. first: the one under the cursor (-1: none);
 * it is read from the server only when now is set, so that moving past it
 * costs nothing. fill: also read the others, slowly.
 */
void meta_want(const meta_ref *refs, int n, int first, int now, int fill);

/* The list shows another folder. */
void meta_new_folder(void);

/* Look something up. What meta_find returns (NULL: nothing yet) is good until
 * meta_unlock. */
void meta_lock(void);
const meta *meta_find(const char *path, int64_t size);
void meta_unlock(void);

#endif
