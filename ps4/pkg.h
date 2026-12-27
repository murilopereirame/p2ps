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
    uint64_t base;       /* where the header and all it points to start */
    uint32_t entries;    /* the table of the files in the package, ... */
    uint32_t table_at;   /* ... at base + this */
    char content_id[40]; /* XXYYYY-CUSA00000_00-ZZZZZZZZZZZZZZZZ */
} pkg_info;

/* Copy len bytes at off to buf; 0 on success. */
typedef int (*pkg_read_fn)(void *user, uint64_t off, void *buf, size_t len);

/* Read the header of a package of size bytes. 0, or -1 with why in err (it
 * is empty if read failed). */
int pkg_read_info(pkg_read_fn read, void *user, uint64_t size, pkg_info *out,
                  char *err, size_t errlen);

/* What the package says about itself, for people. */
typedef struct {
    char name[160];      /* "" if it does not say */
    char version[24];    /* 1.04, or "" */
    uint64_t icon_at;    /* its icon0.png in the file; icon_len 0: none */
    uint32_t icon_len;
} pkg_about;

/* Read that. p is from pkg_read_info. 0, or -1 if read failed; parts that are
 * missing or make no sense are left empty. */
int pkg_read_about(pkg_read_fn read, void *user, const pkg_info *p, pkg_about *out);

/* The name in a param.json (PS5) or param.sfo (PS4), or "". b has a 0 after
 * its len bytes. */
void pkg_param_name(const uint8_t *b, uint32_t len, char *out, size_t n);

/* The title id (CUSA00000) in a content id, or "". */
void pkg_title_id(const pkg_info *p, char out[10]);

#endif
