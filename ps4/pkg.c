/*
 * See pkg.h. A package starts with a header of big-endian numbers. A PS5
 * package has it further back, and starts with a little-endian outer header
 * that says where.
 */
#include <stdio.h>
#include <string.h>

#include "pkg.h"

#define MAGIC_CNT 0x7f434e54u  /* "\x7f" "CNT" */
#define MAGIC_FIH 0x7f464948u  /* "\x7f" "FIH": PS5 */
#define MAGIC_LIH 0x7f4c4948u  /* "\x7f" "LIH": PS5, an update by difference */

#define AT_CONTENT_ID 0x40
#define AT_TYPE       0x74
#define AT_FLAGS      0x78
#define HEAD_LEN      0x80
#define AT_FULL_SIZE  0x430

#define TYPE_AC 0x1b  /* DLC */
#define TYPE_AL 0x1c  /* DLC without data */
#define FLAGS_PATCH 0x40100000u

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint64_t le64(const uint8_t *p)
{
    uint64_t v = 0;
    int i;
    for (i = 7; i >= 0; i--)
        v = v << 8 | p[i];
    return v;
}

int pkg_read_info(pkg_read_fn read, void *user, uint64_t size, pkg_info *out,
                  char *err, size_t errlen)
{
    uint8_t h[HEAD_LEN], full[8];
    uint32_t magic, flags;
    uint64_t at = 0;
    int i;

    memset(out, 0, sizeof(*out));
    out->size = size;
    snprintf(err, errlen, "this is not a package");
    if (size < AT_FULL_SIZE + sizeof(full))
        return -1;
    if (read(user, 0, h, sizeof(h)) != 0)
        goto unread;
    magic = be32(h);
    if (magic == MAGIC_FIH || magic == MAGIC_LIH) {
        out->ps5 = 1;
        at = le64(h + (magic == MAGIC_FIH ? 0x58 : 0x30));
        if (at > size - sizeof(h)) {
            snprintf(err, errlen, "the package is not complete (one part of a split package?)");
            return -1;
        }
        if (read(user, at, h, sizeof(h)) != 0)
            goto unread;
    }
    if (be32(h) != MAGIC_CNT)
        return -1;
    if (!out->ps5) {
        if (read(user, AT_FULL_SIZE, full, sizeof(full)) != 0)
            goto unread;
        if (((uint64_t)be32(full) << 32 | be32(full + 4)) > size) {
            snprintf(err, errlen, "the package is not complete (one part of a split package?)");
            return -1;
        }
    }
    for (i = 0; i < 36; i++) {
        uint8_t ch = h[AT_CONTENT_ID + i];
        if (ch < 0x21 || ch > 0x7e)
            return -1;
        out->content_id[i] = (char)ch;
    }
    out->type = be32(h + AT_TYPE);
    flags = be32(h + AT_FLAGS);
    if (magic == MAGIC_LIH || (flags & FLAGS_PATCH))
        out->kind = PKG_PATCH;
    else if (out->type == TYPE_AC || out->type == TYPE_AL)
        out->kind = PKG_DLC;
    else
        out->kind = PKG_GAME;
    err[0] = '\0';
    return 0;

unread:
    err[0] = '\0';
    return -1;
}

void pkg_title_id(const pkg_info *p, char out[10])
{
    snprintf(out, 10, "%s", strlen(p->content_id) > 16 ? p->content_id + 7 : "");
}
