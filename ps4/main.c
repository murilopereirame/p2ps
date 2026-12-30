/*
 * p2f for PS4 - browse a peer-to-file server and download files to the PS4.
 *
 * Config: /data/p2f/config.ini
 *   url   = https://files.example.com   (or http://10.0.0.1:8000)
 *   token = p2f_...
 *   dest  = /data/p2f/downloads         (or /mnt/usb0/p2f)
 *   ca    = /data/p2f/ca.pem            (optional, HTTPS: trust this CA
 *                                        instead of the built-in bundle)
 *   dns   = 192.168.1.1                 (optional: DNS server for host names)
 *   wireguard = /data/p2f/wg.conf       (optional: reach the server through
 *                                        a WireGuard tunnel; a wg-quick
 *                                        style file with one [Peer])
 *   auto_install = 1                    (optional: X on a .pkg installs it
 *                                        instead of downloading it)
 *
 * Controls (L1 / R1 switch between the file list and the queue, R3 opens the
 * menu of what to do when the queue is finished):
 *   Files:  Up/Down move   Left/Right page   X open folder / queue file
 *           Triangle queue this folder   O parent folder
 *           Square pause the current download   Options refresh
 *           R2 install this .pkg (or all in this folder) while it downloads
 *           L2 choose a mount (shared folder) of the server
 *   Queue:  X pause / resume   Square cancel (remove)   Triangle download next
 *           L2 / R2 move up / down   Options clear finished   O back to files
 */
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include <orbis/libkernel.h>
#include <orbis/Pad.h>
#include <orbis/SystemService.h>
#include <orbis/UserService.h>

#include "after.h"
#include "gfx.h"
#include "install.h"
#include "meta.h"
#include "mounts.h"
#include "p2f.h"
#include "p2f_platform.h"
#include "pkg.h"
#include "power.h"
#include "retry.h"
#include "stream.h"
#include "titles.h"
#include "video_ps4.h"
#include "wg_tunnel.h"

#define APP_DIR     "/data/p2f"
#define CONFIG_PATH APP_DIR "/config.ini"
#define MOUNT_PATH  APP_DIR "/mount.txt"   /* the one chosen last */
#define LOG_PATH    APP_DIR "/p2f.log"
#define QUEUE_PATH  APP_DIR "/queue.txt"
#define AFTER_PATH  APP_DIR "/after.txt"
#define MAX_QUEUE   64
#define MAX_TRIES   8      /* failures counted at once before giving up */
#define RETRY_EXPIRE_DEFAULT 600 /* seconds a failure keeps counting */
#define ROWS        7      /* in the file list */
#define QROWS       8      /* in the queue */
#define REST_US     400000 /* the cursor stays this long: read what is there */

#ifndef P2PS_VERSION
#define P2PS_VERSION "dev"
#endif

/* Colors. */
#define C_BG     0x12161d
#define C_PANEL  0x1d232d
#define C_RAISED 0x303846   /* buttons, empty bars */
#define C_TEXT   0xf4f6f8   /* also the row under the cursor */
#define C_DIM    0xa3abb8
#define C_ONSEL  0x4a5363   /* small text on that row */
#define C_ACCENT 0x5aa9f5   /* downloads */
#define C_OK     0x86dc63   /* installs, success */
#define C_ONOK   0x10200b   /* text on C_OK */
#define C_ERR    0xff8585
#define C_WARN   0xffc061

/* ---- Config and log --------------------------------------------------- */

static char cfg_url[512], cfg_token[256], cfg_dest[512] = APP_DIR "/downloads";
static char cfg_ca[512], cfg_dns[64], cfg_wg[512];
static int cfg_auto_install;
static int cfg_connections;  /* for one download; 0: the default of p2f-lib */
static uint64_t cfg_retry_expire = RETRY_EXPIRE_DEFAULT;

static void trim(char *s)
{
    char *p = s, *e;
    while (*p == ' ' || *p == '\t')
        p++;
    memmove(s, p, strlen(p) + 1);
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'))
        *--e = '\0';
}

static int load_config(void)
{
    char line[1024];
    FILE *f;

    mkdir(APP_DIR, 0777);
    f = fopen(CONFIG_PATH, "r");
    if (!f) {
        f = fopen(CONFIG_PATH, "w");
        if (f) {
            fputs("# p2f for PS4\n"
                  "# http://host:port or https://host[:port]\n"
                  "url   = https://files.example.com\n"
                  "token = p2f_REPLACE_ME\n"
                  "dest  = " APP_DIR "/downloads\n"
                  "# HTTPS with a private CA or a self-signed certificate:\n"
                  "# ca  = " APP_DIR "/ca.pem\n"
                  "# Optional DNS server for host names (default: PS4 settings):\n"
                  "# dns = 1.1.1.1\n"
                  "# Optional WireGuard tunnel to the server (a wg-quick .conf\n"
                  "# file with one [Peer], as exported by most WireGuard servers):\n"
                  "# wireguard = " APP_DIR "/wg.conf\n"
                  "# Seconds a failed try counts toward the 8-try limit before\n"
                  "# it expires (0 = never expire):\n"
                  "# retry_expire = 600\n"
                  "# How many connections fetch one file at the same time, 1 to\n"
                  "# 16. More can be faster on a slow or long path:\n"
                  "# connections = 4\n"
                  "# X on a .pkg file installs it while it downloads (no .pkg is\n"
                  "# saved). Without this, use R2 for that:\n"
                  "# auto_install = 1\n", f);
            fclose(f);
        }
        return -1;
    }
    while (fgets(line, sizeof(line), f)) {
        char *eq;
        trim(line);
        if (line[0] == '#' || line[0] == ';' || !(eq = strchr(line, '=')))
            continue;
        *eq = '\0';
        trim(line);
        trim(eq + 1);
        if (strcasecmp(line, "url") == 0)
            snprintf(cfg_url, sizeof(cfg_url), "%s", eq + 1);
        else if (strcasecmp(line, "token") == 0)
            snprintf(cfg_token, sizeof(cfg_token), "%s", eq + 1);
        else if (strcasecmp(line, "dest") == 0 && eq[1])
            snprintf(cfg_dest, sizeof(cfg_dest), "%s", eq + 1);
        else if (strcasecmp(line, "ca") == 0)
            snprintf(cfg_ca, sizeof(cfg_ca), "%s", eq + 1);
        else if (strcasecmp(line, "dns") == 0)
            snprintf(cfg_dns, sizeof(cfg_dns), "%s", eq + 1);
        else if (strcasecmp(line, "wireguard") == 0)
            snprintf(cfg_wg, sizeof(cfg_wg), "%s", eq + 1);
        else if (strcasecmp(line, "auto_install") == 0)
            cfg_auto_install = atoi(eq + 1) != 0;
        else if (strcasecmp(line, "connections") == 0 && atoi(eq + 1) > 0)
            cfg_connections = atoi(eq + 1);
        else if (strcasecmp(line, "retry_expire") == 0 && eq[1]) {
            char *end;
            long v = strtol(eq + 1, &end, 10);
            if (end != eq + 1 && v >= 0)
                cfg_retry_expire = (uint64_t)v;
        }
    }
    fclose(f);
    {   /* No trailing slash on dest. */
        size_t n = strlen(cfg_dest);
        while (n > 1 && cfg_dest[n - 1] == '/')
            cfg_dest[--n] = '\0';
    }
    return (cfg_url[0] && cfg_token[0] && strstr(cfg_token, "REPLACE") == NULL) ? 0 : -1;
}

static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;

/* Seconds since the app started (for retry expiry). */
static uint64_t now_s(void)
{
    return sceKernelGetProcessTime() / 1000000;
}

static void log_line(const char *fmt, ...)
{
    va_list ap;
    FILE *f;
    pthread_mutex_lock(&log_lock);
    f = fopen(LOG_PATH, "a");
    if (f) {
        va_start(ap, fmt);
        vfprintf(f, fmt, ap);
        va_end(ap);
        fputc('\n', f);
        fclose(f);
    }
    pthread_mutex_unlock(&log_lock);
}

static void notify(const char *msg)
{
    OrbisNotificationRequest req;
    memset(&req, 0, sizeof(req));
    req.type = NotificationRequest;
    req.targetId = -1;
    req.useIconImageUri = 1;
    snprintf(req.message, sizeof(req.message), "%s", msg);
    snprintf(req.iconUri, sizeof(req.iconUri), "cxml://psnotification/tex_icon_system");
    sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}

static void human(uint64_t b, char *out, size_t n)
{
    const char *u[] = { "B", "KB", "MB", "GB", "TB" };
    double v = (double)b;
    int i = 0;
    while (v >= 1024.0 && i < 4) {
        v /= 1024.0;
        i++;
    }
    snprintf(out, n, i ? "%.1f %s" : "%.0f %s", v, u[i]);
}

/* ---- Download queue ---------------------------------------------------- */

/*
 * The queue is an ordered list of items. The worker always takes the first
 * waiting item. Pause stops a download and keeps its bytes on disk (resume
 * continues it); cancel takes the item out of the queue. Unfinished items
 * are saved to QUEUE_PATH, so a paused item is still there after a restart.
 */
enum { Q_WAITING, Q_ACTIVE, Q_PAUSED, Q_DONE, Q_FAILED };

typedef struct {
    int id;
    int state;
    int install;         /* install the .pkg as it comes; do not save it */
    int deferred;        /* it let other packages go first, once */
    int64_t size;        /* from the listing; -1 for a folder or unknown */
    uint64_t done;       /* bytes at the last pause / finish */
    uint64_t total;
    char remote[1024];
    char title_id[10];   /* of the package, once its install began */
    char note[160];      /* why it failed */
} q_item;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake = PTHREAD_COND_INITIALIZER;

static q_item queue[MAX_QUEUE];
static int q_count, q_next_id = 1;

static struct {
    int active;
    int id;              /* the queue item in progress */
    int install;         /* it is an install */
    char name[512];
    p2f_progress prog;
    retry_log fails;     /* recent failed tries; they expire over time */
    volatile int cancel;
    char status[512];
    uint32_t status_color;
} dl;

/* What to do when the queue is finished. */
static struct {
    after_choice what;
    int worked;          /* an item came to its end since that was chosen */
    uint64_t at;         /* when it happens; 0: the queue is not finished */
    int close;           /* the app has to end */
} after;

/* All q_* helpers below run with `lock` held. */

static int q_find(int id)
{
    int i;
    for (i = 0; i < q_count; i++)
        if (queue[i].id == id)
            return i;
    return -1;
}

static int q_first_waiting(void)
{
    int i;
    for (i = 0; i < q_count; i++)
        if (queue[i].state == Q_WAITING)
            return i;
    return -1;
}

static void q_remove_at(int i)
{
    memmove(&queue[i], &queue[i + 1], (size_t)(q_count - i - 1) * sizeof(queue[0]));
    q_count--;
}

/* Move item `from` to position `to`, shifting the items in between. */
static void q_move(int from, int to)
{
    q_item t;
    if (from == to || from < 0 || to < 0 || from >= q_count || to >= q_count)
        return;
    t = queue[from];
    if (from < to)
        memmove(&queue[from], &queue[from + 1], (size_t)(to - from) * sizeof(t));
    else
        memmove(&queue[to + 1], &queue[to], (size_t)(from - to) * sizeof(t));
    queue[to] = t;
}

/* Does it come back paused? A failed install does: it would start again from
 * zero each time the app starts. */
static int saved_paused(const q_item *q)
{
    return q->state == Q_PAUSED || (q->state == Q_FAILED && q->install);
}

static void q_save(void)
{
    FILE *f = fopen(QUEUE_PATH ".tmp", "w");
    int i;
    if (!f)
        return;
    for (i = 0; i < q_count; i++) {
        const q_item *q = &queue[i];
        if (q->state == Q_DONE)
            continue;
        /* An interrupted download comes back as waiting. */
        fprintf(f, "%c%s\t%lld\t%s\n", saved_paused(q) ? 'P' : 'W',
                q->install ? "I" : "", (long long)q->size, q->remote);
    }
    fclose(f);
    rename(QUEUE_PATH ".tmp", QUEUE_PATH);
}

static int q_add(const char *remote, int64_t size, int state, int install)
{
    q_item *q;
    int i;
    for (i = 0; i < q_count; i++) {
        /* Already queued: queueing it again resumes it. */
        if (strcmp(queue[i].remote, remote) == 0 && queue[i].state != Q_DONE) {
            if (queue[i].state == Q_PAUSED || queue[i].state == Q_FAILED)
                queue[i].state = Q_WAITING;
            if (queue[i].state == Q_WAITING)
                queue[i].install = install;
            return 1;
        }
    }
    if (q_count == MAX_QUEUE) {
        /* Full: drop the oldest finished item, if there is one. */
        for (i = 0; i < q_count && queue[i].state != Q_DONE; i++)
            ;
        if (i == q_count)
            return 0;
        q_remove_at(i);
    }
    q = &queue[q_count++];
    memset(q, 0, sizeof(*q));
    q->id = q_next_id++;
    q->state = state;
    q->install = install;
    q->size = size;
    snprintf(q->remote, sizeof(q->remote), "%s", remote);
    return 1;
}

static void q_load(void)
{
    char line[1200];
    FILE *f = fopen(QUEUE_PATH, "r");
    if (!f)
        return;
    while (fgets(line, sizeof(line), f)) {
        char *t1, *t2;
        trim(line);
        t1 = strchr(line, '\t');
        t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
        if (!t2 || !t2[1])
            continue;
        *t2 = '\0';
        q_add(t2 + 1, strtoll(t1 + 1, NULL, 10), line[0] == 'P' ? Q_PAUSED : Q_WAITING,
              line[1] == 'I');
    }
    fclose(f);
}

/* Set, save and start to wait for it. NULL: nothing. */
static void after_set(const after_choice *c)
{
    static const after_choice nothing;
    after.what = c ? *c : nothing;
    after.worked = 0;
    after.at = 0;
    after_save(AFTER_PATH, &after.what);
}

/* ---- Queue actions (UI thread) ---------------------------------------- */

static int queue_push(const char *remote, int64_t size, int install)
{
    int ok;
    pthread_mutex_lock(&lock);
    ok = q_add(remote, size, Q_WAITING, install);
    if (ok) {
        q_save();
        pthread_cond_signal(&wake);
    }
    pthread_mutex_unlock(&lock);
    return ok;
}

static void set_status(uint32_t color, const char *fmt, ...);

/* Pause a waiting or downloading item; resume a paused or failed one. */
static void queue_toggle(int id)
{
    int i, refused = 0;
    pthread_mutex_lock(&lock);
    i = q_find(id);
    if (i >= 0) {
        q_item *q = &queue[i];
        if (q->state == Q_ACTIVE && q->install) {
            refused = 1;  /* it would have to start again from zero */
        } else if (q->state == Q_ACTIVE || q->state == Q_WAITING) {
            if (q->state == Q_ACTIVE && dl.active && dl.id == id) {
                q->done = dl.prog.bytes_done;
                q->total = dl.prog.bytes_total;
                dl.cancel = 1;
            }
            q->state = Q_PAUSED;
        } else if (q->state == Q_PAUSED || q->state == Q_FAILED) {
            q->state = Q_WAITING;
            q->note[0] = '\0';
        }
        q_save();
        pthread_cond_signal(&wake);
    }
    pthread_mutex_unlock(&lock);
    if (refused)
        set_status(C_WARN, "An install cannot be paused (Square in the queue cancels it)");
}

/* Take an item out of the queue (stops it first if it is downloading). */
static void queue_cancel(int id)
{
    int i;
    pthread_mutex_lock(&lock);
    i = q_find(id);
    if (i >= 0) {
        if (dl.active && dl.id == id)
            dl.cancel = 1;
        q_remove_at(i);
        q_save();
        /* It was to be started at the end, and is not installed. */
        if (after.what.action == AFTER_ITEM && after.what.item == id && !after.what.title_id[0])
            after_set(NULL);
    }
    pthread_mutex_unlock(&lock);
}

/* Make this item the next one to download. */
static void queue_make_next(int id)
{
    int i, w;
    pthread_mutex_lock(&lock);
    i = q_find(id);
    if (i >= 0 && queue[i].state != Q_ACTIVE && queue[i].state != Q_DONE) {
        queue[i].state = Q_WAITING;
        queue[i].note[0] = '\0';
        w = q_first_waiting();
        if (w >= 0 && w < i)
            q_move(i, w);
        q_save();
        pthread_cond_signal(&wake);
    }
    pthread_mutex_unlock(&lock);
}

/* Move an item one place up (-1) or down (+1). Returns its new index. */
static int queue_shift(int id, int dir)
{
    int i, j = -1;
    pthread_mutex_lock(&lock);
    i = q_find(id);
    if (i >= 0) {
        j = i + dir;
        if (j < 0 || j >= q_count)
            j = i;
        q_move(i, j);
        q_save();
    }
    pthread_mutex_unlock(&lock);
    return j;
}

/* Remove the finished items from the list. */
static void queue_clear_done(void)
{
    int i;
    pthread_mutex_lock(&lock);
    for (i = q_count - 1; i >= 0; i--)
        if (queue[i].state == Q_DONE)
            q_remove_at(i);
    pthread_mutex_unlock(&lock);
}

/* Pause the download in progress (Square in the file list). */
static void queue_pause_active(void)
{
    int id;
    pthread_mutex_lock(&lock);
    id = dl.active ? dl.id : 0;
    pthread_mutex_unlock(&lock);
    if (id)
        queue_toggle(id);
}

/* Choose what to do, once, when the queue is finished (AFTER_*). item: for
 * AFTER_ITEM, an install in the queue. title_id: for AFTER_APP. name: of what
 * starts. Returns 0 if that cannot be chosen. */
static int queue_after(int action, int item, const char *title_id, const char *name)
{
    after_choice c;
    int i, ok = action >= AFTER_NOTHING && action < AFTER_COUNT;

    memset(&c, 0, sizeof(c));
    c.action = action;
    if (action == AFTER_APP) {
        ok = after_good_title(title_id);
        snprintf(c.title_id, sizeof(c.title_id), "%.9s", title_id);
        after_set_name(&c, name[0] ? name : title_id);
    }
    pthread_mutex_lock(&lock);
    if (action == AFTER_ITEM) {
        i = q_find(item);
        ok = i >= 0 && queue[i].install && queue[i].state != Q_FAILED;
        if (ok) {
            const char *slash = strrchr(queue[i].remote, '/');
            c.item = item;
            snprintf(c.remote, sizeof(c.remote), "%s", queue[i].remote);
            after_set_name(&c, name[0] ? name : slash ? slash + 1 : c.remote);
            if (queue[i].state == Q_DONE)
                snprintf(c.title_id, sizeof(c.title_id), "%s", queue[i].title_id);
        }
    }
    if (ok)
        after_set(&c);
    pthread_mutex_unlock(&lock);
    return ok;
}

/* ---- Download worker -------------------------------------------------- */

static void set_status(uint32_t color, const char *fmt, ...)
{
    va_list ap;
    pthread_mutex_lock(&lock);
    va_start(ap, fmt);
    vsnprintf(dl.status, sizeof(dl.status), fmt, ap);
    va_end(ap);
    dl.status_color = color;
    pthread_mutex_unlock(&lock);
}

static int on_progress(const p2f_progress *p, void *user)
{
    (void)user;
    pthread_mutex_lock(&lock);
    dl.prog = *p;
    dl.prog.current = NULL;  /* do not keep a pointer into the library */
    pthread_mutex_unlock(&lock);
    return dl.cancel;
}

/* A client for the configured server (and CA file, if set). */
static p2f_client *make_client(int timeout_ms)
{
    p2f_client *c = NULL;
    if (p2f_client_new(&c, cfg_url, cfg_token, timeout_ms) != P2F_OK)
        return NULL;
    if (cfg_ca[0])
        p2f_client_set_ca_file(c, cfg_ca);
    if (wg_tunnel_net())
        p2f_client_set_net(c, wg_tunnel_net());
    return c;
}

/* Back off 2, 4, 8 ... 30 s after failed try n; pause or cancel stops it. */
static void back_off(int n)
{
    int s = 2 << (n - 1), k;
    if (s > 30)
        s = 30;
    for (k = 0; k < s * 10 && !dl.cancel; k++)
        sceKernelUsleep(100000);
}

/* Note a failed try. Returns how many count now. */
static int count_failure(const char *remote, const char *why)
{
    int n;
    pthread_mutex_lock(&lock);
    n = retry_fail(&dl.fails, now_s(), cfg_retry_expire);
    pthread_mutex_unlock(&lock);
    log_line("retry %d/%d for %s: %s", n, MAX_TRIES, remote, why);
    if (n < MAX_TRIES)
        set_status(C_DIM, "Retry %d/%d: %s", n, MAX_TRIES, why);
    return n;
}

/*
 * Each failed try counts for cfg_retry_expire seconds and then expires, so
 * a long download that fails now and then keeps going, while one that fails
 * MAX_TRIES times within that time gives up.
 */
static int download_item(p2f_client *c, const char *remote, char *why, size_t whylen)
{
    /* prepare_timeout_ms 0: wait for the server as long as it takes. */
    p2f_download_opts opts = { on_progress, NULL, 1, 30000, 0 };
    int rc, n;

    opts.connections = cfg_connections;

    for (;;) {
        rc = p2f_download_path(c, remote, cfg_dest, &opts, NULL, 0);
        snprintf(why, whylen, "%s", p2f_last_error(c));
        if (rc == P2F_OK || rc == P2F_ERR_ABORT || !p2f_is_retryable(rc))
            return rc;
        n = count_failure(remote, why);
        if (n >= MAX_TRIES)
            return rc;
        back_off(n);
        if (dl.cancel)
            return P2F_ERR_ABORT;
    }
}

/* ---- Streamed install --------------------------------------------------- */

/*
 * Install a .pkg while it downloads: stream.c serves the file on this
 * console and the console's installer (install.h) reads it from there. The
 * package itself is never saved, so only the installed game takes space.
 */
#define INSTALL_SILENT_MS 180000   /* the console says nothing and reads nothing */
#define INSTALL_STUCK_MS  1800000  /* it says it works on it, but nothing moves */
#define INSTALL_LATER 1            /* let the packages behind it go first */

static p2f_client *stream_client(void)
{
    return make_client(15000);
}

static int cancelled(void)
{
    return dl.cancel;
}

static stream *pkg_stream;  /* what read_pkg reads from */

static int read_pkg(void *user, uint64_t off, void *buf, size_t len)
{
    (void)user;
    return stream_read(pkg_stream, off, buf, len, cancelled);
}

/* Is another package waiting behind this one? */
static int installs_waiting(void)
{
    int i, n = 0;
    pthread_mutex_lock(&lock);
    for (i = 0; i < q_count; i++)
        n += queue[i].state == Q_WAITING && queue[i].install;
    pthread_mutex_unlock(&lock);
    return n;
}

static void show_stream(const stream_stats *st)
{
    pthread_mutex_lock(&lock);
    memset(&dl.prog, 0, sizeof(dl.prog));
    dl.prog.files_total = 1;
    dl.prog.bytes_total = st->size;
    /* The installer reads a few parts twice. */
    dl.prog.bytes_done = st->sent < st->size ? st->sent : st->size;
    pthread_mutex_unlock(&lock);
}

/* Feed the installer until it is done. */
static int follow_install(stream *s, const char *remote, char *why, size_t whylen)
{
    stream_stats st;
    uint64_t sent = 0, moved = p2f_platform_now_ms(), polled = 0, still;
    unsigned failures = 0;
    int state = INSTALL_UNKNOWN, finishing = 0;

    for (;;) {
        sceKernelUsleep(200000);
        if (dl.cancel)
            return P2F_ERR_ABORT;
        stream_get_stats(s, &st);
        show_stream(&st);
        if (st.fatal) {
            snprintf(why, whylen, "%s", st.error);
            return P2F_ERR_HTTP;
        }
        if (st.failures != failures) {
            failures = st.failures;
            snprintf(why, whylen, "%s", st.error);
            if (count_failure(remote, st.error) >= MAX_TRIES)
                return P2F_ERR_NET;
        }
        /* Waiting for our server is not the installer's fault. */
        if (st.sent != sent || st.waiting)
            moved = p2f_platform_now_ms();
        sent = st.sent;
        if (sent >= st.size && !finishing) {
            finishing = 1;
            set_status(C_DIM, "The PS4 finishes the install...");
        }

        if (p2f_platform_now_ms() - polled < 1000)
            continue;
        polled = p2f_platform_now_ms();
        state = install_poll(sent >= st.size, why, whylen);
        if (state == INSTALL_DONE)
            return P2F_OK;
        if (state == INSTALL_FAILED)
            return P2F_ERR_IO;
        still = polled > moved ? polled - moved : 0;
        if (still < (state == INSTALL_RUNNING ? INSTALL_STUCK_MS : INSTALL_SILENT_MS))
            continue;
        if (sent >= st.size)
            snprintf(why, whylen, "the PS4 took it all but did not confirm the install; "
                                  "look for it on the home screen");
        else
            snprintf(why, whylen, "the PS4 installer stopped reading");
        return P2F_ERR_IO;
    }
}

/* Remember what the item in progress installs. */
static void note_title(const pkg_info *pkg)
{
    char id[10];
    int i;
    pkg_title_id(pkg, id);
    pthread_mutex_lock(&lock);
    i = q_find(dl.id);
    if (i >= 0 && after_good_title(id))
        snprintf(queue[i].title_id, sizeof(queue[i].title_id), "%s", id);
    pthread_mutex_unlock(&lock);
}

static int install_item(const char *remote, int deferred, char *why, size_t whylen)
{
    p2f_download_opts opts = { on_progress, NULL, 1, 30000, 0 };
    const char *name = strrchr(remote, '/') ? strrchr(remote, '/') + 1 : remote;
    stream_stats st;
    pkg_info pkg;
    stream *s = NULL;
    int rc, n;

    for (;;) {
        rc = stream_open(&s, stream_client, remote, &opts, NULL, why, whylen);
        if (rc == P2F_OK)
            break;
        if (rc == P2F_ERR_ABORT || !p2f_is_retryable(rc))
            return rc;
        n = count_failure(remote, why);
        if (n >= MAX_TRIES)
            return rc;
        back_off(n);
        if (dl.cancel)
            return P2F_ERR_ABORT;
    }
    stream_get_stats(s, &st);
    show_stream(&st);

    pkg_stream = s;
    if (pkg_read_info(read_pkg, NULL, st.size, &pkg, why, whylen) != 0) {
        stream_get_stats(s, &st);
        if (!why[0])
            snprintf(why, whylen, "%s", st.error);
        rc = dl.cancel ? P2F_ERR_ABORT : P2F_ERR_PROTO;
    } else if (pkg.kind != PKG_GAME && !deferred && installs_waiting()) {
        /* An update or DLC needs its game, which may be behind it. */
        rc = INSTALL_LATER;
    } else {
        log_line("install %s: %s, %s %s", remote, pkg.content_id, pkg.ps5 ? "PS5" : "PS4",
                 pkg.kind == PKG_GAME ? "game" : pkg.kind == PKG_PATCH ? "update" : "DLC");
        set_status(C_DIM, "Installing: %s", name);
        note_title(&pkg);
        if (install_start(stream_url(s), &pkg, name, cancelled, why, whylen) != 0) {
            rc = dl.cancel ? P2F_ERR_ABORT : P2F_ERR_IO;
        } else {
            rc = follow_install(s, remote, why, whylen);
            if (rc != P2F_OK)
                install_cancel();
        }
    }
    stream_close(s);
    return rc;
}

/* ---- Worker ------------------------------------------------------------- */

static void *worker(void *arg)
{
    p2f_client *c;
    (void)arg;

    c = make_client(15000);
    if (!c) {
        set_status(C_ERR, "Bad url in config.ini (use http:// or https://)");
        return NULL;
    }

    for (;;) {
        char remote[1024];
        char why[512];
        int rc, id, i, state = -1, install, deferred;

        pthread_mutex_lock(&lock);
        while ((i = q_first_waiting()) < 0)
            pthread_cond_wait(&wake, &lock);
        queue[i].state = Q_ACTIVE;
        id = queue[i].id;
        snprintf(remote, sizeof(remote), "%s", queue[i].remote);
        install = queue[i].install;
        deferred = queue[i].deferred;
        dl.active = 1;
        dl.install = install;
        dl.id = id;
        dl.cancel = 0;
        retry_reset(&dl.fails);
        memset(&dl.prog, 0, sizeof(dl.prog));
        snprintf(dl.name, sizeof(dl.name), "%s", remote);
        pthread_mutex_unlock(&lock);

        log_line("start %s", remote);
        why[0] = '\0';
        if (install)
            rc = install_item(remote, deferred, why, sizeof(why));
        else
            rc = download_item(c, remote, why, sizeof(why));

        /* Record the result on the item, if it is still in the queue. */
        pthread_mutex_lock(&lock);
        i = q_find(id);
        if (i >= 0) {
            q_item *q = &queue[i];
            if (rc == INSTALL_LATER) {
                q->state = Q_WAITING;
                q->deferred = 1;
                q_move(i, q_count - 1);
            } else if (rc == P2F_OK) {
                q->state = Q_DONE;
                q->done = q->total = dl.prog.bytes_total;
                after.worked = 1;
                if (after.what.action == AFTER_ITEM && after.what.item == id) {
                    snprintf(after.what.title_id, sizeof(after.what.title_id), "%s", q->title_id);
                    after_save(AFTER_PATH, &after.what);
                }
            } else if (rc == P2F_ERR_ABORT) {
                /* Paused from the UI (or resumed again already). */
                if (q->state == Q_ACTIVE)
                    q->state = Q_PAUSED;
                q->done = dl.prog.bytes_done;
                q->total = dl.prog.bytes_total;
            } else {
                q->state = Q_FAILED;
                after.worked = 1;
                q->done = dl.prog.bytes_done;
                q->total = dl.prog.bytes_total;
                snprintf(q->note, sizeof(q->note), "%s", why);
            }
            state = queue[q_find(id)].state;
            q_save();
        }
        dl.active = 0;
        dl.id = 0;
        pthread_mutex_unlock(&lock);

        if (rc == P2F_OK) {
            char msg[1100];
            snprintf(msg, sizeof(msg), "%s: %s", install ? "Installed" : "Downloaded", path_text(remote));
            set_status(C_OK, "%s", msg);
            notify(msg);
            log_line("done %s", remote);
        } else if (rc == INSTALL_LATER) {
            set_status(C_DIM, "Later, after the games: %s", path_text(remote));
            log_line("later %s", remote);
        } else if (rc == P2F_ERR_ABORT) {
            if (i < 0) {
                set_status(C_DIM, "Cancelled: %s", path_text(remote));
                log_line("cancelled %s", remote);
            } else {
                set_status(C_DIM, "%s: %s", state == Q_PAUSED ? "Paused" : "Resuming", path_text(remote));
                log_line("paused %s", remote);
            }
        } else {
            char msg[1300];
            snprintf(msg, sizeof(msg), "Failed: %s - %s", path_text(remote), why);
            set_status(C_ERR, "%s", msg);
            notify(msg);
            log_line("%s", msg);
        }
    }
    return NULL;
}

/* ---- When the queue is finished ------------------------------------------ */

/* Nothing is left to do. A paused item is; a failed one is not. */
static int queue_finished(void)
{
    int i;
    for (i = 0; i < q_count; i++)
        if (queue[i].state != Q_DONE && queue[i].state != Q_FAILED)
            return 0;
    return !dl.active;
}

static void tell(uint32_t color, const char *text)
{
    set_status(color, "%s", text);
    notify(text);
    log_line("finished: %s", text);
}

/* End the app (the UI thread does it). */
static void close_app(void)
{
    pthread_mutex_lock(&lock);
    after.close = 1;
    pthread_mutex_unlock(&lock);
}

static void launch(const after_choice *c)
{
    char why[200], msg[500];

    /* The PS4 closes this app for it. */
    if (power_launch(c->title_id, why, sizeof(why)) != 0) {
        snprintf(msg, sizeof(msg), "%s was not started: %s", c->name, why);
        tell(C_ERR, msg);
        return;
    }
    snprintf(msg, sizeof(msg), "Started %s", c->name);
    set_status(C_OK, "%s", msg);
    log_line("finished: %s", msg);
    close_app();
}

static void do_after(const after_choice *c)
{
    char why[200], msg[300];
    int what = c->action == AFTER_REST ? POWER_REST : c->action == AFTER_OFF ? POWER_OFF : POWER_RESTART;

    log_line("finished: do %d %s", c->action, c->title_id);
    if (c->action == AFTER_EXIT) {
        close_app();
    } else if (c->action == AFTER_APP || c->action == AFTER_ITEM) {
        launch(c);
    } else if (power_set(what, why, sizeof(why)) != 0) {
        snprintf(msg, sizeof(msg), "The PS4 did not %s: %s", what == POWER_REST ? "enter rest mode" :
                 what == POWER_OFF ? "turn off" : "restart", why);
        tell(C_ERR, msg);
    }
}

/* Waits for the end of the queue. What was chosen happens once. */
static void *finisher(void *arg)
{
    (void)arg;
    for (;;) {
        after_choice c;
        char msg[300], text[200];
        int go = 0, begin = 0, counting;

        sceKernelUsleep(200000);
        pthread_mutex_lock(&lock);
        c = after.what;
        if (c.action == AFTER_NOTHING || !after.worked || !queue_finished()) {
            after.at = 0;   /* also when something was added in time */
        } else if (c.action == AFTER_ITEM && !c.title_id[0]) {
            after_set(NULL);
            pthread_mutex_unlock(&lock);
            snprintf(msg, sizeof(msg), "%s was not installed, so nothing is started", c.name);
            tell(C_WARN, msg);
            continue;
        } else if (!after.at) {
            after.at = sceKernelGetProcessTime() + AFTER_DELAY * (uint64_t)1000000;
            begin = 1;
        } else if (sceKernelGetProcessTime() >= after.at) {
            after_set(NULL);   /* first: it must not happen again at the next start */
            go = 1;
        }
        counting = after.at != 0;
        pthread_mutex_unlock(&lock);

        if (counting)
            sceSystemServicePowerTick();
        if (begin) {
            after_sentence(&c, "P2PS", "PS4", text, sizeof(text));
            snprintf(msg, sizeof(msg), "The queue is finished. %s in %d seconds.", text, AFTER_DELAY);
            tell(C_DIM, msg);
        }
        if (go)
            do_after(&c);
    }
    return NULL;
}

static void after_restore(void)
{
    int i;
    after_load(AFTER_PATH, &after.what);
    if (after.what.action != AFTER_ITEM || after.what.title_id[0])
        return;
    for (i = 0; i < q_count; i++)
        if (queue[i].install && strcmp(queue[i].remote, after.what.remote) == 0)
            after.what.item = queue[i].id;
    if (!after.what.item)
        after_set(NULL);
}

/* ---- Browser ---------------------------------------------------------- */

static p2f_client *ui_client;
static char cwd[1024];            /* "mount://..." in another mount: p2f.h */
static p2f_entry *entries;
static size_t n_entries;
static int sel, top;
static char browse_err[512];

static int cmp_entry(const void *a, const void *b)
{
    const p2f_entry *x = a, *y = b;
    if (x->is_dir != y->is_dir)
        return y->is_dir - x->is_dir;
    return strcasecmp(x->name, y->name);
}

static void draw(void);

/* Is the first folder of a mount open? */
static int at_top(void)
{
    return !cwd[p2f_mount_len(cwd)];
}

static void load_dir(const char *path)
{
    p2f_entry *e = NULL;
    size_t n = 0;
    int rc;

    browse_err[0] = '\0';
    snprintf(browse_err, sizeof(browse_err), "Loading...");
    draw();
    rc = p2f_list(ui_client, path, &e, &n);
    if (rc != P2F_OK) {
        snprintf(browse_err, sizeof(browse_err), "%s", p2f_last_error(ui_client));
        return;
    }
    browse_err[0] = '\0';
    p2f_entries_free(entries, n_entries);
    qsort(e, n, sizeof(*e), cmp_entry);
    entries = e;
    n_entries = n;
    if (path != cwd)
        snprintf(cwd, sizeof(cwd), "%s", path);
    sel = top = 0;
    meta_new_folder();
}

/* Read the mounts and the open folder again. The first time that the mounts
 * are known it opens the one to begin with. */
static void refresh(void)
{
    int rc, i, first = mounts_count() == 0 && !cwd[0];

    snprintf(browse_err, sizeof(browse_err), "Loading...");
    draw();
    rc = mounts_read(ui_client);
    /* A server from before mounts still has its files. */
    if (rc != P2F_OK && rc != P2F_ERR_HTTP && rc != P2F_ERR_PROTO) {
        snprintf(browse_err, sizeof(browse_err), "%s", p2f_last_error(ui_client));
        return;
    }
    if (first && (i = mounts_first(MOUNT_PATH)) >= 0)
        snprintf(cwd, sizeof(cwd), "%s", mounts_get(i)->path);
    load_dir(cwd);
}

static void open_mount(int i)
{
    load_dir(mounts_get(i)->path);
    if (!browse_err[0])
        mounts_save(MOUNT_PATH, i);
}

static void child_path(const char *name, char *out, size_t n)
{
    if (cwd[0])
        snprintf(out, n, "%s/%s", cwd, name);
    else
        snprintf(out, n, "%s", name);
}

static void go_parent(void)
{
    char parent[1024], *slash;
    char last[256] = "";
    if (at_top())
        return;
    snprintf(parent, sizeof(parent), "%s", cwd);
    slash = strrchr(parent, '/');
    if (slash) {
        snprintf(last, sizeof(last), "%s", slash + 1);
        *slash = '\0';
    } else {
        snprintf(last, sizeof(last), "%s", parent);
        parent[0] = '\0';
    }
    load_dir(parent);
    /* Put the cursor back on the folder we came from. */
    {
        size_t i;
        for (i = 0; i < n_entries; i++) {
            if (strcmp(entries[i].name, last) == 0) {
                sel = (int)i;
                top = sel > ROWS / 2 ? sel - ROWS / 2 : 0;
                break;
            }
        }
    }
}

static int is_pkg(const char *name)
{
    size_t n = strlen(name);
    /* "._x.pkg" is a file that macOS leaves next to x.pkg. */
    return n > 4 && strcasecmp(name + n - 4, ".pkg") == 0 && strncmp(name, "._", 2) != 0;
}

/* Queue every .pkg in a folder and the folders in it for install. Returns
 * how many, or -1 (the status line says why). */
static int queue_packages(const char *dir, int depth)
{
    p2f_entry *e = NULL;
    size_t n = 0, i;
    int count = 0;

    if (p2f_list(ui_client, dir, &e, &n) != P2F_OK) {
        set_status(C_ERR, "%s", p2f_last_error(ui_client));
        return -1;
    }
    qsort(e, n, sizeof(*e), cmp_entry);
    for (i = 0; i < n && count >= 0; i++) {
        char path[1024];
        int more = 0;
        snprintf(path, sizeof(path), "%s/%s", dir, e[i].name);
        if (e[i].is_dir) {
            more = depth < 8 ? queue_packages(path, depth + 1) : 0;
        } else if (is_pkg(e[i].name)) {
            more = queue_push(path, e[i].size, 1) ? 1 : -1;
            if (more < 0)
                set_status(C_ERR, "The queue is full (%d items)", MAX_QUEUE);
        }
        count = more < 0 ? -1 : count + more;
    }
    p2f_entries_free(e, n);
    return count;
}

/* R2: install the .pkg, or every .pkg in the folder, under the cursor. */
static void install_entry(const char *path, const p2f_entry *e)
{
    int n;
    if (!e->is_dir) {
        if (!is_pkg(e->name))
            set_status(C_WARN, "Only .pkg files can be installed: %s", e->name);
        else if (queue_push(path, e->size, 1))
            set_status(C_DIM, "Queued to install: %s", path_text(path));
        else
            set_status(C_ERR, "The queue is full (%d items)", MAX_QUEUE);
        return;
    }
    set_status(C_DIM, "Looking for packages in %s...", path_text(path));
    draw();
    n = queue_packages(path, 0);
    if (n == 0)
        set_status(C_WARN, "No .pkg files in %s", path_text(path));
    else if (n > 0)
        set_status(C_DIM, "Queued to install: %d package%s", n, n == 1 ? "" : "s");
}

/* ---- Drawing ---------------------------------------------------------- */

#define APP_NAME  "P2PS"
#define CONSOLE   "PS4"
#define OWN_TITLE P2PS_TITLE_ID
#define THIS_PS5  0               /* say so when a package is for the other console */

#define LIST_X    96
#define LIST_W    960
#define PANEL_X   1104
#define PANEL_W   720
#define TOP_Y     150
#define ROW_Y     192             /* the first row */
#define ROW_H     84
#define ROW_STEP  92
#define RIGHT     1824

enum { VIEW_FILES, VIEW_QUEUE };
static int view = VIEW_FILES;
static int qsel, qtop;            /* cursor in the queue view */

static uint64_t speed_bps;
static q_item snap[MAX_QUEUE];    /* the queue as drawn this frame */
static int snap_n;

/* The rest of what is drawn this frame. */
static struct {
    int active, install, id, retries;
    uint64_t expires_in;
    p2f_progress prog;
    double frac;                  /* of the transfer, or of the server's preparing */
    char name[512];               /* the remote path */
    char status[512];
    uint32_t color;               /* of the status */
    int next, pending;
    int64_t space;                /* free on the console; -1 if unknown */
    after_choice after;           /* what to do when the queue is finished */
    int after_in;                 /* seconds until that; 0: not yet */
    int close;
} scr;

static const char *base_name(const char *path)
{
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

/* "31.2 GB", without a ".0" */
static void short_size(uint64_t b, char *out, size_t n)
{
    char *dot;
    human(b, out, n);
    if ((dot = strstr(out, ".0 ")))
        memmove(dot, dot + 2, strlen(dot + 2) + 1);
}

static const char *state_name(const q_item *q)
{
    switch (q->state) {
    case Q_ACTIVE: return q->install ? "Installing" : "Downloading";
    case Q_PAUSED: return "Paused";
    case Q_DONE:   return q->install ? "Installed" : "Downloaded";
    case Q_FAILED: return "Failed";
    default:       return q->install ? "Will install" : "Waiting";
    }
}

static uint32_t state_color(const q_item *q)
{
    switch (q->state) {
    case Q_ACTIVE: return q->install ? C_OK : C_ACCENT;
    case Q_FAILED: return C_ERR;
    case Q_PAUSED: return C_WARN;
    default:       return C_DIM;
    }
}

static const char *kind_name(const meta *m)
{
    static const char *const names[2][3] = {
        { "Game", "Update", "DLC" },
        { THIS_PS5 ? "PS4 game" : "PS5 game", THIS_PS5 ? "PS4 update" : "PS5 update",
          THIS_PS5 ? "PS4 DLC" : "PS5 DLC" },
    };
    return names[m->pkg.ps5 != THIS_PS5][m->pkg.kind];
}

/* "4 min left" for the running transfer, or "". */
static void time_left(char *out, size_t n)
{
    uint64_t s, left = scr.prog.bytes_total - scr.prog.bytes_done;
    out[0] = '\0';
    if (speed_bps == 0 || scr.prog.preparing || scr.prog.bytes_total <= scr.prog.bytes_done)
        return;
    s = left / speed_bps;
    if (s < 60)
        snprintf(out, n, "under 1 min left");
    else if (s < 3600)
        snprintf(out, n, "%d min left", (int)((s + 30) / 60));
    else
        snprintf(out, n, "%d h %d min left", (int)(s / 3600), (int)(s / 60 % 60));
}

/* ---- Icons and small parts ---- */

/* A controller button at (x, y), 36 px high: 'x', 'o', 's', 't' for the
 * shapes, or its name. Returns its width. */
static int draw_button(int x, int y, const char *b, uint32_t c)
{
    float l = x, t = y;
    int w;
    if (b[1]) {
        w = gfx_text_width(22, GFX_BOLD, b) + 22;
        gfx_frame(x, y + 1, w, 34, 8, 2, c);
        gfx_text(x + 11, y + 5, 22, GFX_BOLD, c, b, 0);
        return w;
    }
    gfx_ring(l + 18, t + 18, 16.5f, 2, c);
    if (b[0] == 'x') {
        gfx_line(l + 12, t + 12, l + 24, t + 24, 2.5f, c);
        gfx_line(l + 24, t + 12, l + 12, t + 24, 2.5f, c);
    } else if (b[0] == 'o') {
        gfx_ring(l + 18, t + 18, 7, 2.5f, c);
    } else if (b[0] == 's') {
        gfx_frame(x + 11, y + 11, 14, 14, 1, 2.5f, c);
    } else {
        gfx_line(l + 18, t + 11, l + 26, t + 24, 2.5f, c);
        gfx_line(l + 26, t + 24, l + 10, t + 24, 2.5f, c);
        gfx_line(l + 10, t + 24, l + 18, t + 11, 2.5f, c);
    }
    return 36;
}

/* A button and what it does, in the footer. Returns the next x. */
static int draw_hint(int x, const char *b, const char *text)
{
    x += draw_button(x, 986, b, C_TEXT) + 12;
    return x + gfx_text(x, 988, 26, GFX_MEDIUM, C_DIM, text, 0) + 44;
}

/* The app's logo: two brackets and two arrows, on a grid of 60. */
static void draw_logo(int x, int y, float size)
{
    static const struct { float x0, y0, x1, y1, w; uint32_t c; } l[] = {
        { 25, 6, 8, 6, 7, 0x4aa3f0 }, { 8, 6, 8, 54, 7, 0x4aa3f0 }, { 8, 54, 25, 54, 7, 0x4aa3f0 },
        { 35, 6, 52, 6, 7, 0x7ed957 }, { 52, 6, 52, 54, 7, 0x7ed957 }, { 52, 54, 35, 54, 7, 0x7ed957 },
        { 21, 24, 39, 24, 5, 0x7ed957 }, { 33, 18, 39, 24, 5, 0x7ed957 }, { 39, 24, 33, 30, 5, 0x7ed957 },
        { 39, 38, 21, 38, 5, 0x4aa3f0 }, { 27, 32, 21, 38, 5, 0x4aa3f0 }, { 21, 38, 27, 44, 5, 0x4aa3f0 },
    };
    float k = size / 60;
    size_t i;
    for (i = 0; i < sizeof(l) / sizeof(l[0]); i++)
        gfx_line(x + l[i].x0 * k, y + l[i].y0 * k, x + l[i].x1 * k, y + l[i].y1 * k, l[i].w * k, l[i].c);
}

enum { ICON_FOLDER, ICON_PACKAGE, ICON_FILE };

/* An icon on a grid of 32. */
static void draw_icon(int icon, int x, int y, float size, uint32_t c)
{
    static const float folder[] = { 3, 8, 12, 8, 15, 12, 29, 12, 29, 26, 3, 26, 3, 8 };
    static const float box[] = { 4, 10, 16, 4, 28, 10, 28, 23, 16, 29, 4, 23, 4, 10, 16, 16, 28, 10 };
    static const float page[] = { 8, 3, 19, 3, 25, 9, 25, 29, 8, 29, 8, 3 };
    const float *p = icon == ICON_FOLDER ? folder : icon == ICON_PACKAGE ? box : page;
    size_t n = icon == ICON_FOLDER ? 7 : icon == ICON_PACKAGE ? 9 : 6, i;
    float k = size / 32;
    for (i = 0; i + 1 < n; i++)
        gfx_line(x + p[i * 2] * k, y + p[i * 2 + 1] * k, x + p[i * 2 + 2] * k, y + p[i * 2 + 3] * k,
                 2.6f * k, c);
    if (icon == ICON_PACKAGE)
        gfx_line(x + 16 * k, y + 16 * k, x + 16 * k, y + 29 * k, 2.6f * k, c);
    if (icon == ICON_FILE) {
        gfx_line(x + 19 * k, y + 3 * k, x + 19 * k, y + 9 * k, 2.6f * k, c);
        gfx_line(x + 19 * k, y + 9 * k, x + 25 * k, y + 9 * k, 2.6f * k, c);
    }
}

/* The cover of a thing, or an icon where there is none. m can be NULL. */
static void draw_cover(int x, int y, int size, const char *path, int64_t bytes, const meta *m,
                       uint32_t back)
{
    int icon = bytes < 0 ? ICON_FOLDER : is_pkg(base_name(path)) ? ICON_PACKAGE : ICON_FILE;
    if (m && m->state == META_READY && m->has_cover) {
        gfx_image(x, y, size, size == META_BIG ? m->big : m->small, size == META_BIG ? 10 : 6);
        return;
    }
    gfx_round(x, y, size, size, size == META_BIG ? 10 : 6, back);
    draw_icon(icon, x + size * 3 / 16, y + size * 3 / 16, size * 5 / 8.0f,
              icon == ICON_FOLDER ? C_ACCENT : icon == ICON_PACKAGE ? C_OK : C_DIM);
}

static void draw_bar(int x, int y, int w, int h, double frac, uint32_t c)
{
    int fill = (int)(w * (frac < 0 ? 0 : frac > 1 ? 1 : frac));
    gfx_round(x, y, w, h, h / 2, C_RAISED);
    if (fill > 0)
        gfx_round(x, y, fill < h ? h : fill, h, h / 2, c);
}

/* ---- The list ---- */

/* One row. sub can be "". */
static void draw_row(int i, int selected, const char *path, int64_t size, const meta *m,
                     const char *name, const char *sub, const char *right, uint32_t right_color)
{
    int y = ROW_Y + i * ROW_STEP, w = gfx_text_width(26, GFX_MEDIUM, right);
    int x = LIST_X + 24 + META_SMALL + 22, room = LIST_X + LIST_W - 24 - w - 24 - x;
    if (selected)
        gfx_round(LIST_X, y, LIST_W, ROW_H, 14, C_TEXT);
    draw_cover(LIST_X + 24, y + 10, META_SMALL, path, size, m, C_PANEL);
    gfx_text(x, sub[0] ? y + 6 : y + 23, 31, selected ? GFX_SEMI : GFX_MEDIUM,
             selected ? C_BG : C_TEXT, name, room);
    if (sub[0])
        gfx_text(x, y + 44, 24, GFX_MEDIUM, selected ? C_ONSEL : C_DIM, sub, room);
    gfx_text_right(LIST_X + LIST_W - 24, y + 26, 26, GFX_SEMI, selected ? C_ONSEL : right_color, right, 0);
}

/* The name and the line below it. */
static const char *describe(const char *path, int64_t size, const meta *m, char *sub, size_t n)
{
    char a[32];
    sub[0] = '\0';
    if (m && m->state == META_READY && size < 0) {
        if (m->packages)
            snprintf(sub, n, "%d package%s", m->packages, m->packages == 1 ? "" : "s");
        else if (m->files)
            snprintf(sub, n, "%d file%s", m->files, m->files == 1 ? "" : "s");
        else if (!m->folders)
            snprintf(sub, n, "Empty");
        else
            snprintf(sub, n, "%d folder%s", m->folders, m->folders == 1 ? "" : "s");
    } else if (m && m->state == META_READY) {
        short_size((uint64_t)size, a, sizeof(a));
        snprintf(sub, n, "%s%s%s, %s", kind_name(m), m->about.version[0] ? " v" : "",
                 m->about.version, a);
        if (m->about.name[0])
            return m->about.name;
    }
    return base_name(path);
}

static const q_item *in_queue(const char *path)
{
    int i;
    for (i = 0; i < snap_n; i++)
        if (strcmp(snap[i].remote, path) == 0)
            return &snap[i];
    return NULL;
}

/* A menu that is closed: its button, what is chosen and an arrow, at the
 * right end of the line above the list. Returns the width. */
static int draw_closed_menu(const char *button, const char *text, int max, uint32_t c)
{
    int w = gfx_text_width(26, GFX_SEMI, text), bw = gfx_text_width(22, GFX_BOLD, button) + 22;
    int right = LIST_X + LIST_W - 20, y = TOP_Y - 6;
    if (w > max)
        w = max;
    gfx_line(right - 16, y + 16, right - 9, y + 23, 2.5f, c);
    gfx_line(right - 9, y + 23, right - 2, y + 16, 2.5f, c);
    gfx_text(right - 30 - w, y + 4, 26, GFX_SEMI, c, text, w);
    draw_button(right - 30 - w - 14 - bw, y + 1, button, c);
    return 30 + w + 14 + bw;
}

/* The name of the open mount. */
static const char *mount_name(void)
{
    static char name[80];
    int i = mounts_find(cwd);
    snprintf(name, sizeof(name), "%.*s", (int)strcspn(path_text(cwd), "/"), path_text(cwd));
    return i >= 0 ? mounts_get(i)->name : name;
}

static void draw_files(void)
{
    char buf[1100], sub[128], path[1024];
    int i;

    /* Where we are: the server, then the folders. */
    {
        const char *host = strstr(cfg_url, "://") ? strstr(cfg_url, "://") + 3 : cfg_url;
        const char *in = cwd + p2f_mount_len(cwd);
        int w = 0, x = LIST_X + 24;
        in += *in == '/';
        if (mounts_count() > 1 || in > path_text(cwd))
            w = draw_closed_menu("L2", mount_name(), 300, C_TEXT) + 24;
        if (n_entries > ROWS) {
            snprintf(buf, sizeof(buf), "%d of %d", sel + 1, (int)n_entries);
            w += gfx_text_right(LIST_X + LIST_W - 24 - w, TOP_Y, 27, GFX_MEDIUM, C_DIM, buf, 0) + 24;
        }
        snprintf(buf, sizeof(buf), "%.*s%s%s", (int)strcspn(host, "/"), host, *in ? " / " : "", in);
        /* Too long: keep the end. */
        for (i = 0; gfx_text_width(27, GFX_MEDIUM, buf + i) > LIST_W - 48 - w && strchr(buf + i + 1, '/');)
            i = (int)(strchr(buf + i + 1, '/') - buf);
        gfx_text(x, TOP_Y, 27, GFX_MEDIUM, C_DIM, buf + i, LIST_W - 48 - w);
    }
    if (browse_err[0]) {
        gfx_text_wrap(LIST_X + 24, ROW_Y + 22, LIST_W - 48, 31, GFX_MEDIUM,
                      strcmp(browse_err, "Loading...") ? C_ERR : C_DIM, browse_err, 4, 1);
        return;
    }
    if (n_entries == 0)
        gfx_text(LIST_X + 24, ROW_Y + 22, 31, GFX_MEDIUM, C_DIM, "This folder is empty.", 0);
    for (i = 0; i < ROWS && top + i < (int)n_entries; i++) {
        const p2f_entry *e = &entries[top + i];
        const char *name;
        const q_item *q;
        const meta *m;
        uint32_t color = C_DIM;
        child_path(e->name, path, sizeof(path));
        m = meta_find(path, e->is_dir ? -1 : e->size);
        name = describe(path, e->is_dir ? -1 : e->size, m, sub, sizeof(sub));
        buf[0] = '\0';
        if ((q = in_queue(path))) {
            color = q->state == Q_WAITING ? C_ACCENT : state_color(q);
            if (q->id == scr.id && q->state == Q_ACTIVE && !scr.prog.preparing)
                snprintf(buf, sizeof(buf), "%d%%", (int)(scr.frac * 100));
            else
                snprintf(buf, sizeof(buf), "%s", q->state == Q_WAITING ? "In queue" : state_name(q));
        } else if (!e->is_dir && !sub[0]) {
            short_size((uint64_t)e->size, buf, sizeof(buf));
        }
        draw_row(i, top + i == sel, path, e->is_dir ? -1 : e->size, m, name, sub, buf, color);
    }
}

static void draw_queue(void)
{
    char buf[64], sub[128];
    int i;

    if (snap_n == 0) {
        gfx_text(LIST_X + 24, ROW_Y + 22, 31, GFX_MEDIUM, C_DIM, "The queue is empty.", 0);
        return;
    }
    if (snap_n > QROWS)
        snprintf(buf, sizeof(buf), "%d of %d, %d waiting", qsel + 1, snap_n, scr.pending);
    else
        snprintf(buf, sizeof(buf), "%d item%s, %d waiting", snap_n, snap_n == 1 ? "" : "s", scr.pending);
    gfx_text(LIST_X + 24, TOP_Y, 27, GFX_MEDIUM, C_DIM, buf, 0);
    for (i = 0; i < QROWS && qtop + i < snap_n; i++) {
        const q_item *q = &snap[qtop + i];
        const meta *m = meta_find(q->remote, q->size);
        const char *name = describe(q->remote, q->size, m, sub, sizeof(sub));
        if (!sub[0] && q->size >= 0)
            short_size((uint64_t)q->size, sub, sizeof(sub));
        else if (!sub[0])
            snprintf(sub, sizeof(sub), "Folder");
        if (q->state == Q_PAUSED && q->total > 0 && q->done > 0)
            snprintf(buf, sizeof(buf), "Paused, %d%%", (int)((double)q->done * 100 / (double)q->total));
        else
            snprintf(buf, sizeof(buf), "%s", state_name(q));
        draw_row(i, qtop + i == qsel, q->remote, q->size, m, name, sub, buf, state_color(q));
    }
}

/* ---- The details ---- */

/* The cover with a label and the name beside it. */
static void draw_title(const char *path, int64_t size, const meta *m, const char *label,
                       uint32_t color, const char *name)
{
    int x = PANEL_X + 36, y = TOP_Y + 36, tx = x + META_BIG + 30, w = PANEL_X + PANEL_W - 36 - tx;
    int font = 50, lines = gfx_text_wrap(0, 0, w, font, GFX_BOLD, 0, name, 9, 0);
    if (lines > 3 || gfx_text_width(font, GFX_BOLD, name) > 3 * w) {
        font = 34;
        lines = gfx_text_wrap(0, 0, w, font, GFX_BOLD, 0, name, 5, 0);
    }
    draw_cover(x, y, META_BIG, path, size, m, C_RAISED);
    y += META_BIG - lines * (font * 6 / 5);
    gfx_text_wrap(tx, y, w, font, GFX_BOLD, C_TEXT, name, font == 50 ? 3 : 5, 1);
    gfx_text(tx, y - 34, 26, GFX_SEMI, color, label, w);
}

/* Facts go in two columns, row by row. */
static int fact_n, fact_y;

static void draw_fact(const char *label, const char *value, uint32_t color)
{
    int x = PANEL_X + 36 + fact_n % 2 * 340, y = fact_y + fact_n / 2 * 86;
    gfx_text(x, y, 24, GFX_MEDIUM, C_DIM, label, 308);
    gfx_text(x, y + 29, 30, GFX_SEMI, color, value, 308);
    fact_n++;
}

/* A button on the panel. Returns the next x. */
static int draw_action(int x, const char *button, const char *text, int main)
{
    int y = 712, tw = gfx_text_width(28, GFX_SEMI, text);
    int bw = button[1] ? gfx_text_width(22, GFX_BOLD, button) + 22 : 36, w = 28 + bw + 14 + tw + 28;
    uint32_t c = main ? C_ONOK : C_TEXT;
    gfx_round(x, y, w, 64, 14, main ? C_OK : C_RAISED);
    draw_button(x + 28, y + 14, button, c);
    gfx_text(x + 28 + bw + 14, y + 15, 28, GFX_SEMI, c, text, 0);
    return x + w + 18;
}

static void draw_file_panel(void)
{
    char path[1024], a[32], b[48];
    const p2f_entry *e;
    const meta *m;
    int x = PANEL_X + 36, h = 718;
    int64_t size;

    gfx_round(PANEL_X, TOP_Y, PANEL_W, h, 24, C_PANEL);
    if (browse_err[0] || n_entries == 0)
        return;
    e = &entries[sel];
    size = e->is_dir ? -1 : e->size;
    child_path(e->name, path, sizeof(path));
    m = meta_find(path, size);
    fact_n = 0;
    fact_y = TOP_Y + 36 + META_BIG + 28;

    if (e->is_dir) {
        draw_title(path, size, m, "Folder", C_DIM, e->name);
        if (m && m->state == META_READY) {
            snprintf(b, sizeof(b), "%d", m->packages);
            draw_fact("Packages", b, C_TEXT);
            short_size(m->bytes, a, sizeof(a));
            draw_fact("Size of the files", a, C_TEXT);
            snprintf(b, sizeof(b), "%d", m->files);
            draw_fact("Files", b, C_TEXT);
            snprintf(b, sizeof(b), "%d", m->folders);
            draw_fact("Folders", b, C_TEXT);
        }
        x = draw_action(x, "x", "Open", 0);
        if (!m || m->state != META_READY || m->packages || m->folders)
            draw_action(x, "R2", "Install all", 1);
        return;
    }

    short_size((uint64_t)e->size, a, sizeof(a));
    if (!is_pkg(e->name)) {
        draw_title(path, size, m, "File", C_DIM, e->name);
        draw_fact("Size", a, C_TEXT);
        gfx_text(x, fact_y + 86, 24, GFX_MEDIUM, C_DIM, "Saved to", 0);
        gfx_text(x, fact_y + 115, 30, GFX_SEMI, C_TEXT, cfg_dest, PANEL_W - 72);
        draw_action(x, "x", "Download", 0);
        return;
    }

    if (m && m->state == META_READY) {
        draw_title(path, size, m, kind_name(m), C_DIM, m->about.name[0] ? m->about.name : e->name);
        draw_fact("Size", a, C_TEXT);
        draw_fact("Version", m->about.version[0] ? m->about.version : "Not given", C_TEXT);
        draw_fact("Title ID", m->title_id, C_TEXT);
        if (scr.space >= 0 && scr.space >= e->size) {
            short_size((uint64_t)(scr.space - e->size), a, sizeof(a));
            snprintf(b, sizeof(b), "%s free", a);
            draw_fact("After installing", b, C_TEXT);
        } else if (scr.space >= 0) {
            draw_fact("After installing", "Not enough space", C_ERR);
        }
    } else {
        draw_title(path, size, m, "Package", C_DIM, e->name);
        draw_fact("Size", a, C_TEXT);
        gfx_text_wrap(x, fact_y + 90, PANEL_W - 72, 25, GFX_MEDIUM, C_DIM,
                      !m || m->state == META_LOADING ? "Reading the details..." :
                      m->state == META_PREPARING ?
                      "The server is reading this file for the first time. The details come when it is done." :
                      m->error, 3, 1);
    }
    if (cfg_auto_install) {
        draw_action(x, "x", "Install", 1);
    } else {
        x = draw_action(x, "R2", "Install", 1);
        draw_action(x, "x", "Download only", 0);
    }
    if (m && m->state == META_READY)
        gfx_text_wrap(PANEL_X + 36, 794, PANEL_W - 72, 24, GFX_MEDIUM, C_DIM, e->name, 2, 1);
}

static void draw_queue_panel(void)
{
    char a[32], b[32], buf[128];
    const q_item *q;
    const meta *m;
    const char *name;
    int x = PANEL_X + 36, right = PANEL_X + PANEL_W - 36;

    gfx_round(PANEL_X, TOP_Y, PANEL_W, 812, 24, C_PANEL);
    if (snap_n == 0) {
        gfx_text_wrap(x, TOP_Y + 40, PANEL_W - 72, 28, GFX_MEDIUM, C_DIM,
                      cfg_auto_install ? "In the file list, X adds a file or installs a .pkg." :
                      "In the file list, X downloads a file and R2 installs a .pkg.", 3, 1);
        return;
    }
    q = &snap[qsel];
    m = meta_find(q->remote, q->size);
    name = describe(q->remote, q->size, m, buf, sizeof(buf));
    draw_title(q->remote, q->size, m, state_name(q), state_color(q), name);

    fact_n = 0;
    fact_y = TOP_Y + 36 + META_BIG + 28;
    if (q->state != Q_ACTIVE || q->id != scr.id) {
        int64_t size = q->total > 0 ? (int64_t)q->total : q->size;
        if (size >= 0) {
            short_size((uint64_t)size, a, sizeof(a));
            draw_fact("Size", a, C_TEXT);
        }
        if (m && m->state == META_READY && m->about.version[0])
            draw_fact("Version", m->about.version, C_TEXT);
        if (q->state == Q_PAUSED && q->total > 0 && !q->install) {
            short_size(q->done, a, sizeof(a));
            draw_fact("On the disk", a, C_TEXT);
        }
        if (q->note[0]) {
            gfx_text(x, fact_y + (fact_n + 1) / 2 * 86, 24, GFX_MEDIUM, C_DIM, "What went wrong", 0);
            gfx_text_wrap(x, fact_y + (fact_n + 1) / 2 * 86 + 30, PANEL_W - 72, 28, GFX_SEMI, C_ERR,
                          q->note, 4, 1);
        }
        gfx_text_wrap(x, 890, PANEL_W - 72, 24, GFX_MEDIUM, C_DIM, path_text(q->remote), 2, 1);
        return;
    }

    /* The one in progress. */
    snprintf(buf, sizeof(buf), "%d%%", (int)(scr.frac * 100));
    gfx_text(x - 4, 480, 104, GFX_BOLD, C_TEXT, buf, 0);
    time_left(buf, sizeof(buf));
    gfx_text_right(right, 552, 30, GFX_MEDIUM, C_DIM, buf, 0);
    draw_bar(x, 614, PANEL_W - 72, 20, scr.frac,
             scr.prog.preparing ? C_DIM : scr.install ? C_OK : C_ACCENT);
    fact_y = 662;
    if (scr.prog.preparing) {
        gfx_text_wrap(x, fact_y, PANEL_W - 72, 28, GFX_MEDIUM, C_TEXT,
                      "The server reads the whole file once before it can send it. "
                      "That takes a while for a big file.", 3, 1);
    } else {
        short_size(scr.prog.bytes_done, a, sizeof(a));
        short_size(scr.prog.bytes_total, b, sizeof(b));
        /* "26.8 of 42.6 GB": the unit once, if it is the same. */
        if (strchr(a, ' ') && strchr(b, ' ') && strcmp(strchr(a, ' '), strchr(b, ' ')) == 0)
            *strchr(a, ' ') = '\0';
        snprintf(buf, sizeof(buf), "%s of %s", a, b);
        draw_fact("Done", buf, C_TEXT);
        short_size(speed_bps, a, sizeof(a));
        snprintf(buf, sizeof(buf), "%s/s", a);
        draw_fact("Speed", buf, C_TEXT);
        if (scr.retries > 0)
            snprintf(buf, sizeof(buf), scr.expires_in ? "%d of %d, less in %d:%02d" : "%d of %d",
                     scr.retries, MAX_TRIES, (int)(scr.expires_in / 60), (int)(scr.expires_in % 60));
        else
            snprintf(buf, sizeof(buf), "None");
        draw_fact("Retries", buf, scr.retries ? C_WARN : C_TEXT);
        if (!scr.install) {
            snprintf(buf, sizeof(buf), "%d of %d", scr.prog.files_done +
                     (scr.prog.files_done < scr.prog.files_total), scr.prog.files_total);
            draw_fact("File", buf, C_TEXT);
        } else if (scr.space >= 0) {
            short_size((uint64_t)scr.space, a, sizeof(a));
            draw_fact("Free on the console", a, C_TEXT);
        }
    }
    if (scr.install)
        gfx_text_wrap(x, 872, PANEL_W - 72, 25, GFX_MEDIUM, C_DIM,
                      "Keep " APP_NAME " open. If you leave, this install starts again from zero.", 2, 1);
}

/* ---- The menu: when the queue is finished, and the mounts ---- */

/* What to do, and for the last two, what to start; which mount to open. */
enum { MENU_CLOSED, MENU_AFTER, MENU_APPS, MENU_ITEMS, MENU_MOUNTS };
#define MENU_ROWS 8
#define MENU_W    700
#define MENU_ROW  62

static struct {
    int open, sel, top, n;
    title *apps;
    int n_apps;             /* -1: the console does not show them */
    int items[MAX_QUEUE];   /* their ids in the queue */
} menu;

static void open_menu(int which)
{
    int i;
    menu.open = which;
    menu.sel = menu.top = menu.n = 0;
    if (which == MENU_AFTER) {
        menu.n = AFTER_COUNT;
        menu.sel = scr.after.action;
    } else if (which == MENU_APPS) {
        free(menu.apps);
        menu.n_apps = titles_read(&menu.apps, OWN_TITLE);
        menu.n = menu.n_apps > 0 ? menu.n_apps : 0;
        for (i = 0; i < menu.n && scr.after.action == AFTER_APP; i++)
            if (strcmp(menu.apps[i].id, scr.after.title_id) == 0)
                menu.sel = i;
    } else if (which == MENU_MOUNTS) {
        menu.n = mounts_count();
        i = mounts_find(cwd);
        menu.sel = i < 0 ? 0 : i;
    } else if (which == MENU_ITEMS) {
        for (i = 0; i < snap_n; i++) {
            if (!snap[i].install || snap[i].state == Q_FAILED)
                continue;
            if (scr.after.action == AFTER_ITEM && snap[i].id == scr.after.item)
                menu.sel = menu.n;
            menu.items[menu.n++] = snap[i].id;
        }
    }
}

static const q_item *by_id(int id)
{
    int i;
    for (i = 0; i < snap_n; i++)
        if (snap[i].id == id)
            return &snap[i];
    return NULL;
}

/* The name of an item of the queue. Call it between meta_lock and _unlock. */
static const char *item_name(const q_item *q)
{
    static char sub[128];
    return q ? describe(q->remote, q->size, meta_find(q->remote, q->size), sub, sizeof(sub)) :
               "No longer in the queue";
}

static void choose(int action, int item, const char *title_id, const char *name)
{
    int rc = queue_after(action, item, title_id, name);
    if (rc == 0)
        set_status(C_WARN, "That cannot be started when the queue is finished");
    menu.open = MENU_CLOSED;
}

static void menu_buttons(unsigned pressed)
{
    if (menu.open == MENU_MOUNTS && (pressed & (ORBIS_PAD_BUTTON_CIRCLE | ORBIS_PAD_BUTTON_L2 | ORBIS_PAD_BUTTON_R3))) {
        menu.open = MENU_CLOSED;
        return;
    }
    if (pressed & (ORBIS_PAD_BUTTON_CIRCLE | ORBIS_PAD_BUTTON_R3)) {
        open_menu(menu.open == MENU_AFTER || (pressed & ORBIS_PAD_BUTTON_R3) ? MENU_CLOSED : MENU_AFTER);
        return;
    }
    if (menu.n == 0)
        return;
    if (pressed & ORBIS_PAD_BUTTON_UP)
        menu.sel = menu.sel > 0 ? menu.sel - 1 : menu.n - 1;
    if (pressed & ORBIS_PAD_BUTTON_DOWN)
        menu.sel = menu.sel < menu.n - 1 ? menu.sel + 1 : 0;
    if (pressed & ORBIS_PAD_BUTTON_LEFT)
        menu.sel = menu.sel - MENU_ROWS < 0 ? 0 : menu.sel - MENU_ROWS;
    if (pressed & ORBIS_PAD_BUTTON_RIGHT)
        menu.sel = menu.sel + MENU_ROWS >= menu.n ? menu.n - 1 : menu.sel + MENU_ROWS;
    if (!(pressed & ORBIS_PAD_BUTTON_CROSS))
        return;
    if (menu.open == MENU_MOUNTS) {
        menu.open = MENU_CLOSED;
        open_mount(menu.sel);
    } else if (menu.open == MENU_APPS) {
        choose(AFTER_APP, 0, menu.apps[menu.sel].id, menu.apps[menu.sel].name);
    } else if (menu.open == MENU_ITEMS) {
        char name[160];
        meta_lock();
        snprintf(name, sizeof(name), "%s", item_name(by_id(menu.items[menu.sel])));
        meta_unlock();
        choose(AFTER_ITEM, menu.items[menu.sel], "", name);
    } else if (menu.sel == AFTER_APP) {
        open_menu(MENU_APPS);
    } else if (menu.sel == AFTER_ITEM) {
        open_menu(MENU_ITEMS);
    } else {
        choose(menu.sel, 0, "", "");
    }
}

/* What is chosen, over the queue: the closed menu. */
static void draw_after(void)
{
    char what[200], text[240];
    uint32_t c = scr.after.action == AFTER_NOTHING ? C_DIM : C_TEXT;

    after_label(&scr.after, APP_NAME, what, sizeof(what));
    snprintf(text, sizeof(text), "When finished: %s", what);
    draw_closed_menu("R3", text, 520, c);
}

static void draw_menu(void)
{
    static const char *const heads[] = { "", "When the queue is finished", "Start which app?",
                                         "Start which of these, once it is installed?",
                                         "Open which mount of the server?" };
    int x = LIST_X + LIST_W - MENU_W, y = TOP_Y + 44, i, rows, h;
    const char *empty = menu.open == MENU_MOUNTS ?
        "The server did not list any mounts. Options in the file list asks again." : menu.open == MENU_APPS ?
        menu.n_apps < 0 ? "The " CONSOLE " does not let " APP_NAME " see its apps." : "No apps were found." :
        "Nothing in the queue is an install. Only a .pkg that the queue installs can be started.";

    if (menu.sel < menu.top)
        menu.top = menu.sel;
    if (menu.sel >= menu.top + MENU_ROWS)
        menu.top = menu.sel - MENU_ROWS + 1;
    rows = menu.n < MENU_ROWS ? menu.n : MENU_ROWS;
    h = 66 + (menu.n ? rows * MENU_ROW : 100) + 14;
    gfx_round(x - 3, y - 3, MENU_W + 6, h + 6, 21, C_BG);
    gfx_round(x, y, MENU_W, h, 18, C_RAISED);
    gfx_text(x + 28, y + 20, 25, GFX_MEDIUM, C_DIM, heads[menu.open], MENU_W - 200);
    if (menu.n > MENU_ROWS) {
        char at[32];
        snprintf(at, sizeof(at), "%d of %d", menu.sel + 1, menu.n);
        gfx_text_right(x + MENU_W - 28, y + 20, 25, GFX_MEDIUM, C_DIM, at, 0);
    }
    y += 66;
    if (menu.n == 0)
        gfx_text_wrap(x + 28, y + 6, MENU_W - 56, 27, GFX_MEDIUM, C_TEXT, empty, 2, 1);
    for (i = menu.top; i < menu.top + rows; i++, y += MENU_ROW) {
        static const char *const starts[] = { "Launch an app...", "Launch an item of the queue..." };
        int on = i == menu.sel, now;
        char text[200];
        if (menu.open == MENU_AFTER) {
            after_choice c = scr.after;
            c.action = i;
            now = i == scr.after.action;
            if (i >= AFTER_APP && !now)
                snprintf(text, sizeof(text), "%s", starts[i - AFTER_APP]);
            else
                after_label(&c, APP_NAME, text, sizeof(text));
        } else if (menu.open == MENU_MOUNTS) {
            snprintf(text, sizeof(text), "%s", mounts_get(i)->name);
            now = i == mounts_find(cwd);
        } else if (menu.open == MENU_APPS) {
            snprintf(text, sizeof(text), "%s", menu.apps[i].name);
            now = scr.after.action == AFTER_APP && strcmp(menu.apps[i].id, scr.after.title_id) == 0;
        } else {
            snprintf(text, sizeof(text), "%s", item_name(by_id(menu.items[i])));
            now = scr.after.action == AFTER_ITEM && menu.items[i] == scr.after.item;
        }
        if (on)
            gfx_round(x + 12, y, MENU_W - 24, MENU_ROW - 4, 12, C_TEXT);
        gfx_text(x + 28, y + 11, 29, on ? GFX_SEMI : GFX_MEDIUM, on ? C_BG : C_TEXT, text, MENU_W - 110);
        if (now) {   /* a tick */
            gfx_line(x + MENU_W - 58, y + 29, x + MENU_W - 49, y + 38, 3.5f, on ? C_BG : C_OK);
            gfx_line(x + MENU_W - 49, y + 38, x + MENU_W - 33, y + 20, 3.5f, on ? C_BG : C_OK);
        }
    }
}

/* It is about to happen. */
static void draw_countdown(void)
{
    char what[200], text[240];
    int w = 1000, h = 330, x = (GFX_W - w) / 2, y = (GFX_H - h) / 2, tw;

    after_sentence(&scr.after, APP_NAME, CONSOLE, what, sizeof(what));
    snprintf(text, sizeof(text), "%s in %d second%s", what, scr.after_in, scr.after_in == 1 ? "" : "s");
    gfx_round(x - 4, y - 4, w + 8, h + 8, 28, C_BG);
    gfx_round(x, y, w, h, 24, C_RAISED);
    gfx_text(x + 48, y + 44, 28, GFX_MEDIUM, C_DIM, "The queue is finished", 0);
    gfx_text_wrap(x + 48, y + 88, w - 96, 44, GFX_BOLD, C_TEXT, text, 2, 1);
    tw = gfx_text_width(28, GFX_SEMI, "Do nothing");
    gfx_round(x + 48, y + h - 106, 28 + 36 + 14 + tw + 28, 64, 14, C_TEXT);
    draw_button(x + 76, y + h - 92, "o", C_BG);
    gfx_text(x + 126, y + h - 91, 28, GFX_SEMI, C_BG, "Do nothing", 0);
}

/* ---- The whole screen ---- */

/* The transfer in progress, under the file list. */
static void draw_strip(void)
{
    char buf[1200], left[48], a[32], sub[128];
    const char *name;
    const q_item *q;
    const meta *m;
    int x = LIST_X, w, r;

    if (!scr.active) {
        gfx_text(LIST_X + 24, 902, 28, GFX_MEDIUM, scr.status[0] ? scr.color : C_DIM,
                 scr.status[0] ? scr.status : "Nothing is downloading.", RIGHT - LIST_X - 24);
        return;
    }
    q = in_queue(scr.name);
    m = q ? meta_find(scr.name, q->size) : NULL;
    name = describe(scr.name, q ? q->size : 0, m, sub, sizeof(sub));
    draw_cover(x, 886, META_SMALL, scr.name, q ? q->size : 0, m, C_PANEL);
    x += META_SMALL + 24;
    snprintf(buf, sizeof(buf), "%s %s", scr.install ? "Installing" : "Downloading", name);
    w = gfx_text(x, 882, 28, GFX_SEMI, C_TEXT, buf, 700);

    time_left(left, sizeof(left));
    short_size(speed_bps, a, sizeof(a));
    snprintf(buf, sizeof(buf), "%s/s%s%s", a, left[0] ? ", " : "", left);
    r = RIGHT - gfx_text_right(RIGHT, 883, 26, GFX_MEDIUM, C_DIM,
                               scr.prog.preparing ? "The server is preparing the file" : buf, 0);
    snprintf(buf, sizeof(buf), "%d%%", (int)(scr.frac * 100));
    r -= 20 + gfx_text_right(r - 20, 882, 28, GFX_BOLD, C_TEXT, buf, 0);
    if (r - 24 - (x + w + 24) > 60)
        draw_bar(x + w + 24, 893, r - 24 - (x + w + 24), 12, scr.frac,
                 scr.prog.preparing ? C_DIM : scr.install ? C_OK : C_ACCENT);

    /* Below: the last message, and what comes next. */
    w = 0;
    if (scr.next >= 0) {
        const q_item *n = &snap[scr.next];
        name = describe(n->remote, n->size, meta_find(n->remote, n->size), sub, sizeof(sub));
        if (scr.pending > 1)
            snprintf(buf, sizeof(buf), "Next: %s (and %d more)", name, scr.pending - 1);
        else
            snprintf(buf, sizeof(buf), "Next: %s", name);
        w = gfx_text_right(RIGHT, 922, 24, GFX_MEDIUM, C_DIM, buf, 640) + 40;
    }
    gfx_text(x, 922, 24, GFX_MEDIUM, scr.color, scr.status, RIGHT - x - w);
}

static void draw_header(void)
{
    char buf[200], a[32];
    int x = LIST_X, r;

    draw_logo(x, 60, 52);
    x += 52 + 36;
    x += draw_button(x, 68, "L1", C_DIM) + 32;
    {
        static const char *const names[] = { "Files", "Queue" };
        int i;
        for (i = 0; i < 2; i++) {
            int on = i == (view == VIEW_QUEUE), w;
            if (i == 1 && snap_n)
                snprintf(buf, sizeof(buf), "%s %d", names[i], snap_n);
            else
                snprintf(buf, sizeof(buf), "%s", names[i]);
            w = gfx_text(x, 65, 32, GFX_SEMI, on ? C_TEXT : C_DIM, buf, 0);
            if (on)
                gfx_rect(x, 110, w, 5, C_TEXT);
            x += w + 36;
        }
    }
    x += draw_button(x - 4, 68, "R1", C_DIM);

    r = RIGHT - gfx_text_right(RIGHT, 71, 24, GFX_MEDIUM, C_DIM, P2PS_VERSION, 0) - 12;
    r -= gfx_text_right(r, 64, 34, GFX_BOLD, C_TEXT, APP_NAME, 0) + 36;
    if (scr.space >= 0) {
        short_size((uint64_t)scr.space, a, sizeof(a));
        snprintf(buf, sizeof(buf), "%s free", a);
        r -= gfx_text_right(r, 70, 26, GFX_MEDIUM, C_DIM, buf, 0) + 36;
    }
    if (cfg_wg[0]) {
        int up = wg_tunnel_status(buf, sizeof(buf));
        gfx_text_right(r, 70, 26, GFX_MEDIUM, up == 1 ? C_OK : C_WARN, buf, r - x - 40);
    }
}

static void draw_footer(void)
{
    int x = LIST_X;
    if (scr.after_in > 0) {
        draw_hint(x, "o", "Do nothing");
        return;
    }
    if (menu.open) {
        if (menu.n)
            x = draw_hint(x, "x", "Choose");
        draw_hint(x, "o", menu.open == MENU_AFTER || menu.open == MENU_MOUNTS ? "Close" : "Back");
        return;
    }
    if (view == VIEW_FILES) {
        char what[200], text[240];
        if (!at_top())
            x = draw_hint(x, "o", "Back");
        if (!at_top())
            x = draw_hint(x, "t", "Download this whole folder");
        if (scr.active && !scr.install)
            x = draw_hint(x, "s", "Pause the download");
        x = draw_hint(x, "OPTIONS", "Refresh");
        after_label(&scr.after, APP_NAME, what, sizeof(what));
        snprintf(text, sizeof(text), "When finished: %s", what);
        x += draw_button(x, 986, "R3", C_TEXT) + 12;
        gfx_text(x, 988, 26, GFX_MEDIUM, scr.after.action == AFTER_NOTHING ? C_DIM : C_TEXT, text, RIGHT - x);
        return;
    }
    if (snap_n) {
        const q_item *q = &snap[qsel];
        if (q->state == Q_FAILED)
            x = draw_hint(x, "x", "Try again");
        else if (q->state == Q_PAUSED)
            x = draw_hint(x, "x", "Resume");
        else if (q->state == Q_WAITING || (q->state == Q_ACTIVE && !q->install))
            x = draw_hint(x, "x", "Pause");
        x = draw_hint(x, "s", q->state == Q_ACTIVE ? "Cancel" : "Remove");
        if (q->state != Q_ACTIVE && q->state != Q_DONE)
            x = draw_hint(x, "t", "Do next");
        if (snap_n > 1) {
            x = draw_hint(x, "L2", "Move up");
            x = draw_hint(x, "R2", "Move down");
        }
        x = draw_hint(x, "OPTIONS", "Clear finished");
    }
    draw_hint(x, "o", "Files");
}

/* Tell the reader of names and covers what is on the screen. */
static void want_details(void)
{
    static meta_ref refs[QROWS > ROWS ? QROWS : ROWS];
    static char last[1024];
    static uint64_t since;
    int i, n = 0, first = -1;

    if (view == VIEW_FILES) {
        for (i = 0; !browse_err[0] && i < ROWS && top + i < (int)n_entries; i++) {
            const p2f_entry *e = &entries[top + i];
            if (!e->is_dir && !is_pkg(e->name))
                continue;
            if (top + i == sel)
                first = n;
            child_path(e->name, refs[n].path, sizeof(refs[n].path));
            refs[n++].size = e->is_dir ? -1 : e->size;
        }
    } else {
        for (i = 0; i < QROWS && qtop + i < snap_n; i++) {
            const q_item *q = &snap[qtop + i];
            if (q->size >= 0 && !is_pkg(q->remote))
                continue;
            if (qtop + i == qsel)
                first = n;
            snprintf(refs[n].path, sizeof(refs[n].path), "%s", q->remote);
            refs[n++].size = q->size;
        }
    }
    if (first < 0 || strcmp(last, refs[first].path) != 0) {
        since = sceKernelGetProcessTime();
        snprintf(last, sizeof(last), "%s", first < 0 ? "" : refs[first].path);
    }
    /* Do not take bandwidth from a download for what nobody pointed at. */
    meta_want(refs, n, first, sceKernelGetProcessTime() - since >= REST_US, !scr.active);
}

static void draw(void)
{
    static uint64_t space_at;
    int i;

    pthread_mutex_lock(&lock);
    scr.active = dl.active;
    scr.install = dl.install;
    scr.id = dl.id;
    scr.retries = retry_count(&dl.fails, now_s(), cfg_retry_expire);
    scr.expires_in = retry_next_expiry(&dl.fails, now_s(), cfg_retry_expire);
    scr.prog = dl.prog;
    scr.after = after.what;
    scr.after_in = after.at > sceKernelGetProcessTime() ?
                   (int)((after.at - sceKernelGetProcessTime() + 999999) / 1000000) : after.at != 0;
    scr.close = after.close;
    snap_n = q_count;
    memcpy(snap, queue, (size_t)q_count * sizeof(queue[0]));
    snprintf(scr.name, sizeof(scr.name), "%s", dl.name);
    snprintf(scr.status, sizeof(scr.status), "%s", dl.status);
    scr.color = dl.status_color ? dl.status_color : C_DIM;
    pthread_mutex_unlock(&lock);

    if (scr.prog.preparing)
        scr.frac = scr.prog.prepare_total ?
                   (double)scr.prog.prepare_done / (double)scr.prog.prepare_total : 0;
    else
        scr.frac = scr.prog.bytes_total ?
                   (double)scr.prog.bytes_done / (double)scr.prog.bytes_total : 0;
    scr.next = -1;
    scr.pending = 0;
    for (i = 0; i < snap_n; i++) {
        if (snap[i].state == Q_WAITING) {
            if (scr.next < 0)
                scr.next = i;
            scr.pending++;
        }
    }
    if (!space_at || sceKernelGetProcessTime() - space_at > 5000000) {
        space_at = sceKernelGetProcessTime();
        scr.space = install_free_space();
    }
    if (qsel >= snap_n)
        qsel = snap_n ? snap_n - 1 : 0;
    if (qsel < qtop)
        qtop = qsel;
    if (qsel >= qtop + QROWS)
        qtop = qsel - QROWS + 1;
    want_details();

    gfx_clear(C_BG);
    draw_header();
    meta_lock();
    if (view == VIEW_FILES) {
        draw_files();
        draw_file_panel();
        draw_strip();
    } else {
        draw_queue();
        draw_after();
        draw_queue_panel();
        gfx_text(LIST_X + 24, 936, 24, GFX_MEDIUM, scr.color, scr.status, LIST_W - 48);
    }
    if (scr.after_in > 0)
        draw_countdown();
    else if (menu.open)
        draw_menu();
    meta_unlock();
    draw_footer();
    gfx_present();
}

static void draw_message(const char *l1, const char *l2, const char *l3)
{
    int y = 400;
    gfx_clear(C_BG);
    draw_logo(LIST_X, 60, 52);
    gfx_text(LIST_X + 88, 64, 34, GFX_BOLD, C_TEXT, APP_NAME, 0);
    y += gfx_text_wrap(LIST_X, y, 1500, 56, GFX_BOLD, C_TEXT, l1, 2, 1) * 67 + 20;
    if (l2)
        y += gfx_text_wrap(LIST_X, y, 1500, 32, GFX_MEDIUM, C_TEXT, l2, 4, 1) * 38 + 16;
    if (l3)
        gfx_text_wrap(LIST_X, y, 1500, 28, GFX_MEDIUM, C_DIM, l3, 4, 1);
    gfx_present();
}

/* ---- Input ------------------------------------------------------------ */

static int pad = -1;

static void pad_init(void)
{
    OrbisUserServiceInitializeParams p = { 256 };
    int user = 0;
    sceUserServiceInitialize(&p);
    sceUserServiceGetInitialUser(&user);
    scePadInit();
    pad = scePadOpen(user, 0, 0, NULL);
}

static unsigned pad_buttons(void)
{
    OrbisPadData d;
    if (pad < 0)
        return 0;
    memset(&d, 0, sizeof(d));
    if (scePadReadState(pad, &d) != 0 || !d.connected)
        return 0;
    return d.buttons;
}

/* ---- Main ------------------------------------------------------------- */

int main(void)
{
    pthread_t th;
    unsigned prev = 0;
    uint64_t repeat_at = 0;
    uint64_t last_bytes = 0;
    uint64_t last_us = 0;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (video_init() != 0)
        for (;;) sceKernelUsleep(1000000);
    sceSystemServiceHideSplashScreen();
    pad_init();

    if (load_config() != 0) {
        for (;;) {
            draw_message("Set up the server first.",
                         "Edit " CONFIG_PATH " (FTP), then start the app again.",
                         "It needs url = https://<your server> and token = p2f_... (dest is the folder for downloads).");
        }
    }
    mkdir(cfg_dest, 0777);
    if (cfg_dns[0] && p2f_set_dns_server(cfg_dns) != P2F_OK) {
        for (;;)
            draw_message("The dns value in config.ini is not valid.",
                         "Use an IPv4 address, for example dns = 1.1.1.1", NULL);
    }
    if (cfg_wg[0]) {
        static char why[512];
        if (wg_tunnel_start(cfg_wg, why, sizeof(why)) != 0) {
            log_line("wireguard: %s", why);
            for (;;)
                draw_message("WireGuard could not start.", why,
                             "Fix the file or remove the wireguard line, then restart the app.");
        }
        log_line("wireguard: started (%s)", cfg_wg);
    }
    ui_client = make_client(10000);
    if (!ui_client) {
        for (;;)
            draw_message("The url in config.ini is not valid.",
                         "Use https://files.example.com or http://10.0.0.1:8000", NULL);
    }
    q_load();
    after_restore();
    pthread_create(&th, NULL, worker, NULL);
    pthread_create(&th, NULL, finisher, NULL);
    meta_start(stream_client, APP_DIR "/covers");
    log_line("app start, server %s", cfg_url);
    refresh();

    for (;;) {
        unsigned b = pad_buttons();
        unsigned pressed = b & ~prev;
        uint64_t now = sceKernelGetProcessTime();

        /* Hold Up/Down to repeat. */
        if (b & (ORBIS_PAD_BUTTON_UP | ORBIS_PAD_BUTTON_DOWN)) {
            if (pressed & (ORBIS_PAD_BUTTON_UP | ORBIS_PAD_BUTTON_DOWN)) {
                repeat_at = now + 330000;
            } else if (now >= repeat_at) {
                pressed |= b & (ORBIS_PAD_BUTTON_UP | ORBIS_PAD_BUTTON_DOWN);
                repeat_at = now + 50000;
            }
        }
        prev = b;

        if (scr.close)
            break;

        if (scr.after_in > 0) {
            menu.open = MENU_CLOSED;
            if (pressed & ORBIS_PAD_BUTTON_CIRCLE)
                choose(AFTER_NOTHING, 0, "", "");
            pressed = 0;
        } else if (menu.open) {
            menu_buttons(pressed);
            pressed = 0;
        } else if (pressed & ORBIS_PAD_BUTTON_R3) {
            view = VIEW_QUEUE;
            open_menu(MENU_AFTER);
            pressed = 0;
        }

        if (pressed & ORBIS_PAD_BUTTON_R1)
            view = VIEW_QUEUE;
        if (pressed & ORBIS_PAD_BUTTON_L1)
            view = VIEW_FILES;

        if (view == VIEW_QUEUE) {
            /* snap is the queue as drawn on the last frame. */
            int id = qsel < snap_n ? snap[qsel].id : 0;
            if (snap_n > 0) {
                if (pressed & ORBIS_PAD_BUTTON_UP)
                    qsel = qsel > 0 ? qsel - 1 : snap_n - 1;
                if (pressed & ORBIS_PAD_BUTTON_DOWN)
                    qsel = qsel < snap_n - 1 ? qsel + 1 : 0;
                if (pressed & ORBIS_PAD_BUTTON_LEFT)
                    qsel = qsel - QROWS < 0 ? 0 : qsel - QROWS;
                if (pressed & ORBIS_PAD_BUTTON_RIGHT)
                    qsel = qsel + QROWS >= snap_n ? snap_n - 1 : qsel + QROWS;
            }
            if (id && (pressed & ORBIS_PAD_BUTTON_CROSS))
                queue_toggle(id);
            if (id && (pressed & ORBIS_PAD_BUTTON_SQUARE))
                queue_cancel(id);
            if (id && (pressed & ORBIS_PAD_BUTTON_TRIANGLE))
                queue_make_next(id);
            if (id && (pressed & (ORBIS_PAD_BUTTON_L2 | ORBIS_PAD_BUTTON_R2))) {
                int j = queue_shift(id, (pressed & ORBIS_PAD_BUTTON_L2) ? -1 : 1);
                if (j >= 0)
                    qsel = j;   /* the cursor follows the item */
            }
            if (pressed & ORBIS_PAD_BUTTON_OPTIONS)
                queue_clear_done();
            if (pressed & ORBIS_PAD_BUTTON_CIRCLE)
                view = VIEW_FILES;
        } else {
            if (n_entries > 0) {
                if (pressed & ORBIS_PAD_BUTTON_UP)
                    sel = sel > 0 ? sel - 1 : (int)n_entries - 1;
                if (pressed & ORBIS_PAD_BUTTON_DOWN)
                    sel = sel < (int)n_entries - 1 ? sel + 1 : 0;
                if (pressed & ORBIS_PAD_BUTTON_LEFT)
                    sel = sel - ROWS < 0 ? 0 : sel - ROWS;
                if (pressed & ORBIS_PAD_BUTTON_RIGHT)
                    sel = sel + ROWS >= (int)n_entries ? (int)n_entries - 1 : sel + ROWS;
                if (sel < top)
                    top = sel;
                if (sel >= top + ROWS)
                    top = sel - ROWS + 1;
            }
            if ((pressed & ORBIS_PAD_BUTTON_CROSS) && n_entries > 0) {
                char p[1024];
                child_path(entries[sel].name, p, sizeof(p));
                if (entries[sel].is_dir)
                    load_dir(p);
                else if (cfg_auto_install && is_pkg(entries[sel].name))
                    install_entry(p, &entries[sel]);
                else if (queue_push(p, entries[sel].size, 0))
                    set_status(C_DIM, "Queued: %s", path_text(p));
                else
                    set_status(C_ERR, "The queue is full (%d items)", MAX_QUEUE);
            }
            if ((pressed & ORBIS_PAD_BUTTON_R2) && n_entries > 0) {
                char p[1024];
                child_path(entries[sel].name, p, sizeof(p));
                install_entry(p, &entries[sel]);
            }
            if ((pressed & ORBIS_PAD_BUTTON_TRIANGLE) && !at_top()) {
                if (queue_push(cwd, -1, 0))
                    set_status(C_DIM, "Queued folder: %s", path_text(cwd));
                else
                    set_status(C_ERR, "The queue is full (%d items)", MAX_QUEUE);
            }
            if (pressed & ORBIS_PAD_BUTTON_CIRCLE)
                go_parent();
            if (pressed & ORBIS_PAD_BUTTON_SQUARE)
                queue_pause_active();
            if (pressed & ORBIS_PAD_BUTTON_OPTIONS)
                refresh();
            if (pressed & ORBIS_PAD_BUTTON_L2)
                open_menu(MENU_MOUNTS);
        }

        /* Speed, sampled every second; keep the console awake. */
        if (now - last_us >= 1000000) {
            uint64_t done;
            pthread_mutex_lock(&lock);
            done = dl.active ? dl.prog.bytes_done : 0;
            pthread_mutex_unlock(&lock);
            if (done >= last_bytes && last_us) {
                uint64_t inst = (done - last_bytes) * 1000000 / (now - last_us);
                speed_bps = speed_bps ? (speed_bps * 7 + inst * 3) / 10 : inst;
            } else {
                speed_bps = 0;
            }
            last_bytes = done;
            last_us = now;
            if (dl.active)
                sceSystemServicePowerTick();
        }

        draw();
    }
    log_line("app: closed, the queue is finished");
    sceSystemServiceLoadExec("exit", NULL);
    for (;;)
        sceKernelUsleep(1000000);
}
