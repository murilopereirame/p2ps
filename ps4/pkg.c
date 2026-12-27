/*
 * See pkg.h. A package starts with a header of big-endian numbers. A PS5
 * package has it further back, and starts with a little-endian outer header
 * that says where.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "pkg.h"

#define MAGIC_CNT 0x7f434e54u  /* "\x7f" "CNT" */
#define MAGIC_FIH 0x7f464948u  /* "\x7f" "FIH": PS5 */
#define MAGIC_LIH 0x7f4c4948u  /* "\x7f" "LIH": PS5, an update by difference */

#define AT_ENTRIES    0x10
#define AT_TABLE      0x18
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
    out->base = at;
    out->entries = be32(h + AT_ENTRIES);
    out->table_at = be32(h + AT_TABLE);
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

/* ---- The name, version and icon ----------------------------------------- */

#define ENTRY_LEN       32
#define MAX_ENTRIES     4096
#define ENTRY_ENCRYPTED 0x80000000u
#define ID_PARAM_SFO    0x1000       /* PS4 */
#define ID_PARAM_JSON   0x2000       /* PS5 */
#define ID_ICON0_PNG    0x1200
#define MAX_PARAM       (1024 * 1024)
#define MAX_ICON        (8 * 1024 * 1024)

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
}

static uint32_t le16(const uint8_t *p)
{
    return (uint32_t)p[1] << 8 | p[0];
}

/* "01.04" -> "1.04" */
static void set_version(pkg_about *out, const char *v)
{
    while (v[0] == '0' && v[1] >= '0' && v[1] <= '9')
        v++;
    snprintf(out->version, sizeof(out->version), "%s", v);
}

/* A text value of a param.sfo, or "". The caller put a 0 after its end. */
static const char *sfo_text(const uint8_t *b, uint32_t len, const char *key)
{
    uint32_t keys, data, n, i;
    if (len < 20 || memcmp(b, "\0PSF", 4) != 0)
        return "";
    keys = le32(b + 8);
    data = le32(b + 12);
    n = le32(b + 16);
    if (keys > len || data > len || n > (len - 20) / 16)
        return "";
    for (i = 0; i < n; i++) {
        const uint8_t *e = b + 20 + i * 16;
        uint32_t k = keys + le16(e), d = le32(e + 12), size = le32(e + 4);
        if (k >= len || strcmp((const char *)b + k, key) != 0)
            continue;
        if (e[3] != 2 || size == 0 || d > len - data || size > len - data - d ||
            !memchr(b + data + d, 0, size))
            return "";
        return (const char *)b + data + d;
    }
    return "";
}

static const char *json_text(const cJSON *o, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsString(v) && v->valuestring ? v->valuestring : "";
}

static void read_json(const char *text, pkg_about *out)
{
    cJSON *root = cJSON_Parse(text);
    const cJSON *names = cJSON_GetObjectItemCaseSensitive(root, "localizedParameters");
    const cJSON *lang = cJSON_GetObjectItemCaseSensitive(names, json_text(names, "defaultLanguage"));
    const char *v = json_text(root, "contentVersion");
    if (!lang)
        lang = cJSON_GetObjectItemCaseSensitive(names, "en-US");
    snprintf(out->name, sizeof(out->name), "%s", json_text(lang, "titleName"));
    set_version(out, v[0] ? v : json_text(root, "masterVersion"));
    cJSON_Delete(root);
}

/* A name can have line breaks. */
static void one_line(char *s)
{
    for (; *s; s++)
        if ((unsigned char)*s < 32)
            *s = ' ';
}

void pkg_param_name(const uint8_t *b, uint32_t len, char *out, size_t n)
{
    pkg_about about;
    memset(&about, 0, sizeof(about));
    if (len >= 4 && memcmp(b, "\0PSF", 4) == 0)
        snprintf(about.name, sizeof(about.name), "%s", sfo_text(b, len, "TITLE"));
    else
        read_json((const char *)b, &about);
    one_line(about.name);
    snprintf(out, n, "%s", about.name);
}

int pkg_read_about(pkg_read_fn read, void *user, const pkg_info *p, pkg_about *out)
{
    uint64_t room = p->size - p->base;
    uint8_t *table = NULL, *b = NULL;
    uint32_t i;
    int rc = -1;

    memset(out, 0, sizeof(*out));
    if (p->entries == 0 || p->entries > MAX_ENTRIES || p->table_at > room ||
        (uint64_t)p->entries * ENTRY_LEN > room - p->table_at)
        return 0;
    table = malloc((size_t)p->entries * ENTRY_LEN);
    if (!table || read(user, p->base + p->table_at, table, (size_t)p->entries * ENTRY_LEN) != 0)
        goto out;
    for (i = 0; i < p->entries; i++) {
        const uint8_t *e = table + i * ENTRY_LEN;
        uint32_t id = be32(e), off = be32(e + 16), len = be32(e + 20);
        if ((be32(e + 8) & ENTRY_ENCRYPTED) || len == 0 || off > room || len > room - off)
            continue;
        if (id == ID_ICON0_PNG && len <= MAX_ICON) {
            out->icon_at = p->base + off;
            out->icon_len = len;
        } else if ((id == ID_PARAM_SFO || id == ID_PARAM_JSON) && len <= MAX_PARAM && !b) {
            b = malloc((size_t)len + 1);
            if (!b || read(user, p->base + off, b, len) != 0)
                goto out;
            b[len] = 0;
            if (id == ID_PARAM_JSON) {
                read_json((const char *)b, out);
            } else {
                const char *v = p->kind == PKG_DLC ? "" : sfo_text(b, len, "APP_VER");
                snprintf(out->name, sizeof(out->name), "%s", sfo_text(b, len, "TITLE"));
                set_version(out, v[0] ? v : sfo_text(b, len, "VERSION"));
            }
        }
    }
    one_line(out->name);
    rc = 0;
out:
    free(table);
    free(b);
    return rc;
}

void pkg_title_id(const pkg_info *p, char out[10])
{
    snprintf(out, 10, "%s", strlen(p->content_id) > 16 ? p->content_id + 7 : "");
}
