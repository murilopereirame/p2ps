/*
 * What a console package (.pkg) is, read from its header. No console code.
 * The same file is in P2PS and P5F.
 */
#ifndef PKG_H
#define PKG_H

#include <stddef.h>
#include <stdint.h>

enum { PKG_GAME, PKG_PATCH, PKG_DLC };

typedef struct {
    int ps5;             /* a PS5 package; else a PS4 one */
    int kind;            /* PKG_GAME, PKG_PATCH or PKG_DLC */
    uint32_t type;       /* the header's content type (0x1a game, ...) */
    uint64_t size;       /* of the file */
    char content_id[40]; /* XXYYYY-CUSA00000_00-ZZZZZZZZZZZZZZZZ */
} pkg_info;

/* Copy len bytes at off to buf; 0 on success. */
typedef int (*pkg_read_fn)(void *user, uint64_t off, void *buf, size_t len);

/* Read the header of a package of size bytes. 0, or -1 with why in err (it
 * is empty if read failed). */
int pkg_read_info(pkg_read_fn read, void *user, uint64_t size, pkg_info *out,
                  char *err, size_t errlen);

/* The title id (CUSA00000) in a content id, or "". */
void pkg_title_id(const pkg_info *p, char out[10]);

#endif
