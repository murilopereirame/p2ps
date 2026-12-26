/*
 * See meta.h.
 *
 * Reading a package costs the server something: it hashes a file completely
 * before it sends any of it (once), and it answers only some 30 such requests
 * a minute. So the file under the cursor goes first, the others follow at a
 * slow pace, and if the server has to hash one of those, the rest of the
 * folder is left alone.
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "meta.h"
#include "p2f_platform.h"

#pragma GCC diagnostic ignored "-Wunused-function"   /* stb_image has many */
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STBI_NO_FAILURE_STRINGS
#define STBI_NO_THREAD_LOCALS
#define STBI_MAX_DIMENSIONS 4096
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#define SLOTS        48
#define RETRY_MS     10000   /* ask again after this, if it is still wanted */
#define FILL_MS      4000    /* one file that nobody pointed at per this time, ... */
#define FILL_BURST   8       /* ... after this many at once */
#define CACHE_FILES  512     /* on the disk, up to 240 KB each */
#define PIECES       2       /* kept in memory while a package is read */

typedef struct {
    meta m;
    char path[1024];
    int64_t size;
    int used;
    int on_disk;             /* 1: the cache on the disk was not asked yet */
    int asked;               /* the server was */
    uint64_t retry_at;
    uint64_t seen;           /* when it was last wanted */
} slot;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static slot slots[SLOTS];
static meta_ref want[META_MAX_WANT];
static int n_want, want_first = -1, want_now, want_fill, fill_blocked;
static uint64_t ticks;

static p2f_client *(*make_client)(void);
static char cache_dir[512];

/* ---- For the UI thread -------------------------------------------------- */

void meta_lock(void)
{
    pthread_mutex_lock(&lock);
}

void meta_unlock(void)
{
    pthread_mutex_unlock(&lock);
}

static slot *find(const char *path, int64_t size)
{
    int i;
    for (i = 0; i < SLOTS; i++)
        if (slots[i].used && slots[i].size == size && strcmp(slots[i].path, path) == 0)
            return &slots[i];
    return NULL;
}

const meta *meta_find(const char *path, int64_t size)
{
    slot *s = find(path, size);
    return s ? &s->m : NULL;
}

void meta_want(const meta_ref *refs, int n, int first, int now, int fill)
{
    int i;
    if (n > META_MAX_WANT)
        n = META_MAX_WANT;
    pthread_mutex_lock(&lock);
    memcpy(want, refs, (size_t)n * sizeof(refs[0]));
    n_want = n;
    want_first = first;
    want_now = now;
    want_fill = fill;
    ticks++;
    for (i = 0; i < n; i++) {
        slot *s = find(refs[i].path, refs[i].size);
        if (s)
            s->seen = ticks;
    }
    pthread_cond_signal(&changed);
    pthread_mutex_unlock(&lock);
}

void meta_new_folder(void)
{
    int i;
    pthread_mutex_lock(&lock);
    fill_blocked = 0;
    /* What is in the folders can have changed (Options refreshes the list). */
    for (i = 0; i < SLOTS; i++)
        if (slots[i].used && slots[i].m.is_dir)
            slots[i].asked = 0;
    pthread_mutex_unlock(&lock);
}

/* ---- Pictures ----------------------------------------------------------- */

/* Scale the middle square of an RGBA picture to size x size. */
static void shrink(const uint8_t *in, int w, int h, uint32_t *out, int size)
{
    int side = w < h ? w : h, x0 = (w - side) / 2, y0 = (h - side) / 2, i, j, x, y;
    for (j = 0; j < size; j++) {
        int ya = y0 + (int)((int64_t)j * side / size), yb = y0 + (int)((int64_t)(j + 1) * side / size);
        if (yb <= ya)
            yb = ya + 1;
        for (i = 0; i < size; i++) {
            int xa = x0 + (int)((int64_t)i * side / size), xb = x0 + (int)((int64_t)(i + 1) * side / size);
            uint32_t r = 0, g = 0, b = 0, n;
            if (xb <= xa)
                xb = xa + 1;
            for (y = ya; y < yb; y++) {
                for (x = xa; x < xb; x++) {
                    const uint8_t *p = in + ((size_t)y * w + x) * 4;
                    r += p[0] * p[3] / 255;   /* on black where it is transparent */
                    g += p[1] * p[3] / 255;
                    b += p[2] * p[3] / 255;
                }
            }
            n = (uint32_t)(xb - xa) * (yb - ya);
            out[j * size + i] = r / n << 16 | g / n << 8 | b / n;
        }
    }
}

/* The small cover from the big one. */
static void make_small(const uint32_t *big, uint32_t *small)
{
    uint8_t *t = malloc(META_BIG * META_BIG * 4);
    int i;
    if (!t)
        return;
    for (i = 0; i < META_BIG * META_BIG; i++) {
        t[i * 4] = big[i] >> 16 & 0xff;
        t[i * 4 + 1] = big[i] >> 8 & 0xff;
        t[i * 4 + 2] = big[i] & 0xff;
        t[i * 4 + 3] = 255;
    }
    shrink(t, META_BIG, META_BIG, small, META_SMALL);
    free(t);
}

/* ---- The cache on the disk ---------------------------------------------- */

#define CACHE_MAGIC "p2fmeta1"

typedef struct {
    char magic[8];
    char path[1024];
    int64_t size;
    pkg_info pkg;
    pkg_about about;
    char title_id[10];
    int32_t has_cover;
    char error[160];         /* why it is not a package, or "" */
} cache_head;

/* Each package has one of CACHE_FILES places, by its hash, and takes it over
 * from what was there. So the cache never grows past that. */
static void cache_path(const char *path, int64_t size, char *out, size_t n)
{
    uint64_t h = 14695981039346656037ull;   /* FNV-1a */
    const char *p;
    int i;
    for (p = path; *p; p++)
        h = (h ^ (uint8_t)*p) * 1099511628211ull;
    for (i = 0; i < 8; i++)
        h = (h ^ (uint8_t)(size >> (8 * i))) * 1099511628211ull;
    snprintf(out, n, "%s/%03d", cache_dir, (int)((h ^ h >> 32) % CACHE_FILES));
}

static int cache_load(const char *path, int64_t size, meta *m)
{
    static uint8_t rgb[META_BIG * META_BIG * 3];
    static cache_head h;
    char name[600];
    FILE *f;
    int ok, i;

    cache_path(path, size, name, sizeof(name));
    f = fopen(name, "rb");
    if (!f)
        return -1;
    ok = fread(&h, sizeof(h), 1, f) == 1 && memcmp(h.magic, CACHE_MAGIC, 8) == 0 &&
         strncmp(h.path, path, sizeof(h.path)) == 0 && h.size == size &&
         (!h.has_cover || fread(rgb, sizeof(rgb), 1, f) == 1);
    fclose(f);
    if (!ok)
        return -1;
    h.about.name[sizeof(h.about.name) - 1] = '\0';
    h.about.version[sizeof(h.about.version) - 1] = '\0';
    h.title_id[sizeof(h.title_id) - 1] = '\0';
    h.error[sizeof(h.error) - 1] = '\0';
    memcpy(m->error, h.error, sizeof(m->error));
    m->pkg = h.pkg;
    m->about = h.about;
    memcpy(m->title_id, h.title_id, sizeof(m->title_id));
    m->has_cover = h.has_cover;
    if (h.has_cover) {
        for (i = 0; i < META_BIG * META_BIG; i++)
            m->big[i] = (uint32_t)rgb[i * 3] << 16 | (uint32_t)rgb[i * 3 + 1] << 8 | rgb[i * 3 + 2];
        make_small(m->big, m->small);
    }
    m->state = h.error[0] ? META_FAILED : META_READY;
    return 0;
}

static void cache_save(const char *path, int64_t size, const meta *m)
{
    static uint8_t rgb[META_BIG * META_BIG * 3];
    static cache_head h;
    char name[600], tmp[620];
    FILE *f;
    int ok, i;

    memset(&h, 0, sizeof(h));
    memcpy(h.magic, CACHE_MAGIC, 8);
    snprintf(h.path, sizeof(h.path), "%s", path);
    h.size = size;
    memcpy(h.error, m->error, sizeof(h.error));
    h.pkg = m->pkg;
    h.about = m->about;
    memcpy(h.title_id, m->title_id, sizeof(h.title_id));
    h.has_cover = m->has_cover;
    for (i = 0; m->has_cover && i < META_BIG * META_BIG; i++) {
        rgb[i * 3] = m->big[i] >> 16 & 0xff;
        rgb[i * 3 + 1] = m->big[i] >> 8 & 0xff;
        rgb[i * 3 + 2] = m->big[i] & 0xff;
    }
    cache_path(path, size, name, sizeof(name));
    snprintf(tmp, sizeof(tmp), "%s.tmp", name);
    f = fopen(tmp, "wb");
    if (!f)
        return;
    ok = fwrite(&h, sizeof(h), 1, f) == 1 && (!m->has_cover || fwrite(rgb, sizeof(rgb), 1, f) == 1);
    if (fclose(f) != 0 || !ok || rename(tmp, name) != 0)
        unlink(tmp);
}

/* ---- Reading from the server -------------------------------------------- */

static struct {
    const char *path;        /* what is being read */
    int64_t size;            /* as the listing says */
    int preparing;           /* the server hashes it first */
    p2f_client *client;
    p2f_file *file;
    struct { int64_t index; uint8_t *data; } piece[PIECES];
    int next;
} job;

/* Has it left the screen? Then stop reading it. */
static int unwanted(void)
{
    int i, found = 0;
    pthread_mutex_lock(&lock);
    for (i = 0; i < n_want; i++)
        found |= want[i].size == job.size && strcmp(want[i].path, job.path) == 0;
    pthread_mutex_unlock(&lock);
    return !found;
}

static int on_open(const p2f_progress *p, void *user)
{
    (void)user;
    if (p->preparing)
        job.preparing = 1;   /* that can take minutes: come back later */
    return p->preparing || unwanted();
}

static int on_piece(void *user, size_t index, size_t bytes, int ready)
{
    (void)user; (void)index; (void)bytes; (void)ready;
    return unwanted();
}

static int read_file(void *user, uint64_t off, void *buf, size_t len)
{
    uint64_t size = (uint64_t)p2f_file_piece_size(job.file);
    uint8_t *to = buf;
    int i, rc, tries;
    (void)user;

    if (off > (uint64_t)p2f_file_size(job.file) || len > (uint64_t)p2f_file_size(job.file) - off)
        return -1;
    while (len > 0) {
        int64_t index = (int64_t)(off / size);
        size_t in = (size_t)(off % size), n = size - in < len ? size - in : len;
        for (i = 0; i < PIECES && (!job.piece[i].data || job.piece[i].index != index); i++)
            ;
        if (i == PIECES) {
            i = job.next;
            job.next = (i + 1) % PIECES;
            job.piece[i].index = -1;
            if (!job.piece[i].data && !(job.piece[i].data = malloc(size)))
                return -1;
            for (tries = 0;; tries++) {
                rc = p2f_file_fetch(job.client, job.file, (size_t)index, 1,
                                    &job.piece[i].data, 15000, on_piece, NULL);
                if (rc == P2F_OK)
                    break;
                if (rc == P2F_ERR_ABORT || !p2f_is_retryable(rc) || tries == 2)
                    return -1;
            }
            job.piece[i].index = index;
        }
        memcpy(to, job.piece[i].data + in, n);
        to += n;
        off += n;
        len -= n;
    }
    return 0;
}

static void read_cover(meta *m)
{
    uint8_t *png = malloc(m->about.icon_len), *rgba;
    int w, h, n;
    if (png && read_file(NULL, m->about.icon_at, png, m->about.icon_len) == 0 &&
        (rgba = stbi_load_from_memory(png, (int)m->about.icon_len, &w, &h, &n, 4))) {
        shrink(rgba, w, h, m->big, META_BIG);
        make_small(m->big, m->small);
        m->has_cover = 1;
        stbi_image_free(rgba);
    }
    free(png);
}

/* Read a package. Returns 0, or -1 if it did not work this time. */
static int read_package(meta *m)
{
    p2f_download_opts opts = { on_open, NULL, 1, 15000, 0 };
    int i, rc = p2f_file_open(job.client, job.path, &opts, &job.file);

    m->state = META_FAILED;
    if (rc != P2F_OK) {
        snprintf(m->error, sizeof(m->error), "%s", p2f_last_error(job.client));
        if (job.preparing)
            m->state = META_PREPARING;
        return -1;
    }
    if (pkg_read_info(read_file, NULL, (uint64_t)p2f_file_size(job.file), &m->pkg, m->error, sizeof(m->error)) != 0) {
        rc = m->error[0] ? 0 : -1;   /* 0: not a package, and it never will be */
    } else {
        rc = pkg_read_about(read_file, NULL, &m->pkg, &m->about);
        if (rc == 0) {
            pkg_title_id(&m->pkg, m->title_id);
            if (m->about.icon_len)
                read_cover(m);
            m->state = META_READY;
        }
    }
    if (rc != 0)
        snprintf(m->error, sizeof(m->error), "%s", p2f_last_error(job.client));
    p2f_file_close(job.file);
    for (i = 0; i < PIECES; i++)
        free(job.piece[i].data);
    memset(job.piece, 0, sizeof(job.piece));
    return rc;
}

static int is_package(const char *name)
{
    size_t n = strlen(name);
    return n > 4 && strcasecmp(name + n - 4, ".pkg") == 0 && strncmp(name, "._", 2) != 0;
}

static int read_folder(meta *m)
{
    p2f_entry *e = NULL;
    size_t n = 0, i;
    m->state = META_FAILED;
    if (p2f_list(job.client, job.path, &e, &n) != P2F_OK) {
        snprintf(m->error, sizeof(m->error), "%s", p2f_last_error(job.client));
        return -1;
    }
    for (i = 0; i < n; i++) {
        if (e[i].is_dir) {
            m->folders++;
            continue;
        }
        m->files++;
        m->packages += is_package(e[i].name);
        m->bytes += e[i].size > 0 ? (uint64_t)e[i].size : 0;
    }
    p2f_entries_free(e, n);
    m->state = META_READY;
    return 0;
}

/* ---- The thread --------------------------------------------------------- */

/* The slot of a wanted thing; takes the one that was not wanted for the
 * longest time if it has none. */
static slot *slot_for(const meta_ref *r)
{
    slot *s = find(r->path, r->size), *old = &slots[0];
    int i;
    if (s)
        return s;
    for (i = 0; i < SLOTS; i++) {
        if (!slots[i].used) {
            old = &slots[i];
            break;
        }
        if (slots[i].seen < old->seen)
            old = &slots[i];
    }
    s = old;
    if (!s->m.big) {
        s->m.big = malloc(META_BIG * META_BIG * 4);
        s->m.small = malloc(META_SMALL * META_SMALL * 4);
        if (!s->m.big || !s->m.small) {
            free(s->m.big);
            free(s->m.small);
            s->m.big = s->m.small = NULL;
            return NULL;
        }
    }
    {
        uint32_t *big = s->m.big, *small = s->m.small;
        memset(s, 0, sizeof(*s));
        s->m.big = big;
        s->m.small = small;
    }
    memcpy(s->path, r->path, sizeof(s->path));
    s->size = r->size;
    s->m.is_dir = r->size < 0;
    s->on_disk = r->size >= 0;
    s->used = 1;
    s->seen = ticks;
    return s;
}

enum { DO_NOTHING, DO_CACHE, DO_READ, DO_FILL };

/* What to do next (with the lock held). */
static int pick(meta_ref *out, uint64_t now, int may_fill)
{
    slot *s;
    int i;

    for (i = 0; i < n_want; i++) {
        s = slot_for(&want[i]);
        if (s && s->on_disk) {
            *out = want[i];
            return DO_CACHE;
        }
    }
    if (want_first >= 0 && want_first < n_want && want_now) {
        s = find(want[want_first].path, want[want_first].size);
        if (s && !s->on_disk && (!s->asked || (s->retry_at && now >= s->retry_at))) {
            *out = want[want_first];
            return DO_READ;
        }
    }
    for (i = 0; want_fill && i < n_want; i++) {
        s = find(want[i].path, want[i].size);
        if (!s || s->on_disk || s->asked || i == want_first)
            continue;
        if (s->m.is_dir || (may_fill && !fill_blocked)) {
            *out = want[i];
            return DO_FILL;
        }
    }
    return DO_NOTHING;
}

static void *loader(void *arg)
{
    static uint32_t big[META_BIG * META_BIG], small[META_SMALL * META_SMALL];
    static meta_ref r;
    double budget = FILL_BURST;
    uint64_t last = p2f_platform_now_ms();
    (void)arg;

    for (;;) {
        uint64_t now = p2f_platform_now_ms();
        meta m;
        slot *s;
        int what, rc = 0, keep;

        budget += (double)(now - last) / FILL_MS;
        if (budget > FILL_BURST)
            budget = FILL_BURST;
        last = now;

        pthread_mutex_lock(&lock);
        what = pick(&r, now, budget >= 1);
        if (what == DO_NOTHING) {
            /* meta_want signals on every frame; that is often enough. */
            pthread_cond_wait(&changed, &lock);
            pthread_mutex_unlock(&lock);
            p2f_platform_sleep_ms(30);
            continue;
        }
        pthread_mutex_unlock(&lock);

        memset(&m, 0, sizeof(m));
        m.big = big;
        m.small = small;
        m.is_dir = r.size < 0;
        if (what == DO_CACHE) {
            rc = cache_load(r.path, r.size, &m);
        } else {
            job.path = r.path;
            job.size = r.size;
            job.preparing = 0;
            if (!job.client)
                job.client = make_client();
            if (!job.client)
                rc = -1;
            else if (r.size < 0)
                rc = read_folder(&m);
            else
                rc = read_package(&m);
            if (r.size >= 0)
                budget -= budget >= 1;
            if (rc == 0 && r.size >= 0)
                cache_save(r.path, r.size, &m);
        }
        /* Left the screen before it was done: as if it was never asked. */
        keep = what == DO_CACHE || rc == 0 || job.preparing || !unwanted();

        pthread_mutex_lock(&lock);
        s = find(r.path, r.size);
        if (s) {
            s->on_disk = 0;
            if (what == DO_CACHE) {
                s->asked = rc == 0;
            } else if (keep) {
                s->asked = 1;
                s->retry_at = rc == 0 ? 0 : p2f_platform_now_ms() + RETRY_MS;
            }
            if (rc == 0 || (what != DO_CACHE && keep)) {
                uint32_t *b = s->m.big, *t = s->m.small;
                s->m = m;
                s->m.big = b;
                s->m.small = t;
                if (m.has_cover) {
                    memcpy(b, big, sizeof(big));
                    memcpy(t, small, sizeof(small));
                }
            }
        }
        if (what == DO_FILL && job.preparing)
            fill_blocked = 1;
        pthread_mutex_unlock(&lock);
    }
    return NULL;
}

void meta_start(p2f_client *(*new_client)(void), const char *dir)
{
    pthread_t th;
    pthread_attr_t attr;
    make_client = new_client;
    snprintf(cache_dir, sizeof(cache_dir), "%s", dir);
    mkdir(cache_dir, 0777);
    /* TLS needs more than a small default stack. Without the thread the app
     * works, it only shows no details. */
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 1024 * 1024);
    if (pthread_create(&th, &attr, loader, NULL) == 0)
        pthread_detach(th);
    pthread_attr_destroy(&attr);
}
