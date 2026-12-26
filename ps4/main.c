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
 * Controls (L1 / R1 switch between the file list and the queue):
 *   Files:  Up/Down move   Left/Right page   X open folder / queue file
 *           Triangle queue this folder   O parent folder
 *           Square pause the current download   Options refresh
 *           R2 install this .pkg (or all in this folder) while it downloads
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

#include "gfx.h"
#include "install.h"
#include "p2f.h"
#include "p2f_platform.h"
#include "pkg.h"
#include "retry.h"
#include "stream.h"
#include "wg_tunnel.h"

#define APP_DIR     "/data/p2f"
#define CONFIG_PATH APP_DIR "/config.ini"
#define LOG_PATH    APP_DIR "/p2f.log"
#define QUEUE_PATH  APP_DIR "/queue.txt"
#define MAX_QUEUE   64
#define MAX_TRIES   8      /* failures counted at once before giving up */
#define RETRY_EXPIRE_DEFAULT 600 /* seconds a failure keeps counting */
#define ROWS        16

/* Colors. */
#define C_BG     0x14161c
#define C_PANEL  0x1f232c
#define C_TEXT   0xe6e8ee
#define C_DIM    0x8a91a3
#define C_ACCENT 0x4c8dff
#define C_OK     0x3ccf7a
#define C_ERR    0xff5a5a
#define C_SEL    0x2b3a5c
#define C_WARN   0xffb84c

/* ---- Config and log --------------------------------------------------- */

static char cfg_url[512], cfg_token[256], cfg_dest[512] = APP_DIR "/downloads";
static char cfg_ca[512], cfg_dns[64], cfg_wg[512];
static int cfg_auto_install;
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

static int install_item(const char *remote, int deferred, char *why, size_t whylen)
{
    p2f_download_opts opts = { on_progress, NULL, 1, 30000, 0 };
    const char *name = strrchr(remote, '/') ? strrchr(remote, '/') + 1 : remote;
    stream_stats st;
    pkg_info pkg;
    stream *s = NULL;
    int rc, n;

    for (;;) {
        rc = stream_open(&s, stream_client, remote, &opts, why, whylen);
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
            } else if (rc == P2F_ERR_ABORT) {
                /* Paused from the UI (or resumed again already). */
                if (q->state == Q_ACTIVE)
                    q->state = Q_PAUSED;
                q->done = dl.prog.bytes_done;
                q->total = dl.prog.bytes_total;
            } else {
                q->state = Q_FAILED;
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
            snprintf(msg, sizeof(msg), "%s: %s", install ? "Installed" : "Downloaded", remote);
            set_status(C_OK, "%s", msg);
            notify(msg);
            log_line("done %s", remote);
        } else if (rc == INSTALL_LATER) {
            set_status(C_DIM, "Later, after the games: %s", remote);
            log_line("later %s", remote);
        } else if (rc == P2F_ERR_ABORT) {
            if (i < 0) {
                set_status(C_DIM, "Cancelled: %s", remote);
                log_line("cancelled %s", remote);
            } else {
                set_status(C_DIM, "%s: %s", state == Q_PAUSED ? "Paused" : "Resuming", remote);
                log_line("paused %s", remote);
            }
        } else {
            char msg[1300];
            snprintf(msg, sizeof(msg), "Failed: %s - %s", remote, why);
            set_status(C_ERR, "%s", msg);
            notify(msg);
            log_line("%s", msg);
        }
    }
    return NULL;
}

/* ---- Browser ---------------------------------------------------------- */

static p2f_client *ui_client;
static char cwd[1024];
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
    if (!cwd[0])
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
            set_status(C_DIM, "Queued to install: %s", path);
        else
            set_status(C_ERR, "The queue is full (%d items)", MAX_QUEUE);
        return;
    }
    set_status(C_DIM, "Looking for packages in %s...", path);
    draw();
    n = queue_packages(path, 0);
    if (n == 0)
        set_status(C_WARN, "No .pkg files in %s", path);
    else if (n > 0)
        set_status(C_DIM, "Queued to install: %d package%s", n, n == 1 ? "" : "s");
}

/* ---- Drawing ---------------------------------------------------------- */

enum { VIEW_FILES, VIEW_QUEUE };
static int view = VIEW_FILES;
static int qsel, qtop;            /* cursor in the queue view */

static uint64_t speed_bps;
static q_item snap[MAX_QUEUE];    /* the queue as drawn this frame */
static int snap_n;

static const char *state_name(int s)
{
    switch (s) {
    case Q_ACTIVE: return "DOWNLOADING";
    case Q_PAUSED: return "PAUSED";
    case Q_DONE:   return "DONE";
    case Q_FAILED: return "FAILED";
    default:       return "WAITING";
    }
}

static uint32_t state_color(int s)
{
    switch (s) {
    case Q_ACTIVE: return C_ACCENT;
    case Q_DONE:   return C_OK;
    case Q_FAILED: return C_ERR;
    case Q_PAUSED: return C_WARN;
    default:       return C_DIM;
    }
}

static void draw_files(void)
{
    char buf[1100], a[32];
    int i, y = 220;

    snprintf(buf, sizeof(buf), "/%s", cwd);
    gfx_text(80, 170, 3, C_ACCENT, buf, 60);
    if (browse_err[0]) {
        gfx_text(100, y, 3, strcmp(browse_err, "Loading...") ? C_ERR : C_DIM, browse_err, 70);
    } else if (n_entries == 0) {
        gfx_text(100, y, 3, C_DIM, "(empty folder)", 0);
    }
    for (i = 0; !browse_err[0] && i < ROWS && top + i < (int)n_entries; i++) {
        const p2f_entry *e = &entries[top + i];
        int row_y = y + i * 34;
        if (top + i == sel)
            gfx_rect(70, row_y - 6, 1780, 34, C_SEL);
        gfx_text(90, row_y, 3, e->is_dir ? C_ACCENT : C_TEXT, e->is_dir ? "[D]" : "   ", 0);
        gfx_text(190, row_y, 3, e->is_dir ? C_ACCENT : C_TEXT, e->name, 55);
        if (!e->is_dir) {
            human((uint64_t)e->size, a, sizeof(a));
            gfx_text(1600, row_y, 3, C_DIM, a, 0);
        }
    }
    if (n_entries > ROWS) {
        snprintf(buf, sizeof(buf), "%d / %d", sel + 1, (int)n_entries);
        gfx_text(1600, 170, 3, C_DIM, buf, 0);
    }
}

static void draw_queue(const p2f_progress *prog, int active_id)
{
    char buf[1100], a[32], b[32];
    int i, y = 220, waiting = 0;

    for (i = 0; i < snap_n; i++)
        waiting += snap[i].state == Q_WAITING;
    if (snap_n == 0) {
        gfx_text(80, 170, 3, C_ACCENT, "Queue", 0);
        gfx_text(100, y, 3, C_DIM, "The queue is empty. Add files with X in the file list.", 0);
        return;
    }
    if (qsel < snap_n && snap[qsel].state == Q_FAILED && snap[qsel].note[0]) {
        snprintf(buf, sizeof(buf), "Failed: %s", snap[qsel].note);
        gfx_text(80, 170, 3, C_ERR, buf, 60);
    } else {
        snprintf(buf, sizeof(buf), "Queue: %d item%s, %d waiting", snap_n,
                 snap_n == 1 ? "" : "s", waiting);
        gfx_text(80, 170, 3, C_ACCENT, buf, 60);
    }
    if (snap_n > ROWS) {
        snprintf(buf, sizeof(buf), "%d / %d", qsel + 1, snap_n);
        gfx_text(1600, 170, 3, C_DIM, buf, 0);
    }

    for (i = 0; i < ROWS && qtop + i < snap_n; i++) {
        const q_item *q = &snap[qtop + i];
        int row_y = y + i * 34;
        uint64_t done = q->done, total = q->total;
        if (qtop + i == qsel)
            gfx_rect(70, row_y - 6, 1780, 34, C_SEL);
        gfx_text(90, row_y, 3, state_color(q->state),
                 !q->install ? state_name(q->state) :
                 q->state == Q_ACTIVE ? "INSTALLING" :
                 q->state == Q_WAITING ? "TO INSTALL" :
                 q->state == Q_DONE ? "INSTALLED" : state_name(q->state), 0);
        snprintf(buf, sizeof(buf), "%s%s", q->remote, q->size < 0 ? "/" : "");
        gfx_text(400, row_y, 3, q->state == Q_DONE ? C_DIM : C_TEXT, buf, 44);

        if (q->id == active_id && q->state == Q_ACTIVE) {
            done = prog->bytes_done;
            total = prog->bytes_total;
        }
        buf[0] = '\0';
        if (total > 0 && q->state != Q_DONE) {
            snprintf(buf, sizeof(buf), "%5.1f%%", (double)done * 100.0 / (double)total);
            human(total, b, sizeof(b));
            snprintf(buf + strlen(buf), sizeof(buf) - strlen(buf), " of %s", b);
        } else if (total > 0 || q->size >= 0) {
            human(total > 0 ? total : (uint64_t)q->size, a, sizeof(a));
            snprintf(buf, sizeof(buf), "%s", a);
        } else {
            snprintf(buf, sizeof(buf), "folder");
        }
        gfx_text(1490, row_y, 3, C_DIM, buf, 15);
    }
}

static void draw(void)
{
    char buf[1100], a[32], b[32];
    int i, active, install, retries, active_id, pending = 0, next = -1;
    uint64_t expires_in;
    p2f_progress prog;
    char name[512], status[512];
    uint32_t scol;

    pthread_mutex_lock(&lock);
    active = dl.active;
    install = dl.install;
    active_id = dl.id;
    retries = retry_count(&dl.fails, now_s(), cfg_retry_expire);
    expires_in = retry_next_expiry(&dl.fails, now_s(), cfg_retry_expire);
    prog = dl.prog;
    snap_n = q_count;
    memcpy(snap, queue, (size_t)q_count * sizeof(queue[0]));
    snprintf(name, sizeof(name), "%s", dl.name);
    snprintf(status, sizeof(status), "%s", dl.status);
    scol = dl.status_color ? dl.status_color : C_DIM;
    pthread_mutex_unlock(&lock);

    for (i = 0; i < snap_n; i++) {
        if (snap[i].state == Q_WAITING) {
            if (next < 0)
                next = i;
            pending++;
        }
    }
    if (qsel >= snap_n)
        qsel = snap_n ? snap_n - 1 : 0;
    if (qsel < qtop)
        qtop = qsel;
    if (qsel >= qtop + ROWS)
        qtop = qsel - ROWS + 1;

    gfx_clear(C_BG);

    /* Header. */
    gfx_text(80, 50, 5, C_TEXT, "P2PS", 0);
    gfx_text(280, 66, 3, C_DIM, "Powered by P2F", 0);
    if (cfg_wg[0]) {
        int up = wg_tunnel_status(buf, sizeof(buf));
        gfx_text(760, 70, 2, up == 1 ? C_OK : C_DIM, buf, 45);
    }
    snprintf(buf, sizeof(buf), "%s -> %s", cfg_url, cfg_dest);
    gfx_text(80, 120, 2, C_DIM, buf, 70);

    /* Tabs (L1 / R1). */
    gfx_rect(view == VIEW_FILES ? 1490 : 1660, 52, view == VIEW_FILES ? 150 : 200, 44, C_SEL);
    gfx_text(1505, 62, 3, view == VIEW_FILES ? C_TEXT : C_DIM, "Files", 0);
    snprintf(buf, sizeof(buf), "Queue %d", snap_n);
    gfx_text(1675, 62, 3, view == VIEW_QUEUE ? C_TEXT : C_DIM, buf, 0);
    gfx_text(1430, 66, 2, C_DIM, "L1", 0);
    gfx_text(1870, 66, 2, C_DIM, "R1", 0);

    if (view == VIEW_FILES)
        draw_files();
    else
        draw_queue(&prog, active_id);

    /* Download panel. */
    gfx_rect(60, 790, 1800, 200, C_PANEL);
    if (active && prog.preparing) {
        /* The server reads and hashes a big file once before it can send
         * it. That can take minutes; the library waits (Square pauses). */
        double frac = prog.prepare_total ? (double)prog.prepare_done / (double)prog.prepare_total : 0.0;
        gfx_text(90, 810, 3, C_TEXT, name, 62);
        gfx_rect(90, 855, 1740, 30, 0x2c3240);
        gfx_rect(90, 855, (int)(1740 * frac), 30, C_DIM);
        if (prog.prepare_total) {
            human(prog.prepare_done, a, sizeof(a));
            human(prog.prepare_total, b, sizeof(b));
            snprintf(buf, sizeof(buf), "Server is preparing the file: %s of %s", a, b);
        } else {
            snprintf(buf, sizeof(buf), "Server is preparing the file (large files take a while)...");
        }
        gfx_text(90, 900, 3, C_DIM, buf, 0);
    } else if (active) {
        double frac = prog.bytes_total ? (double)prog.bytes_done / (double)prog.bytes_total : 0.0;
        gfx_text(90, 810, 3, C_TEXT, name, 62);
        gfx_rect(90, 855, 1740, 30, 0x2c3240);
        gfx_rect(90, 855, (int)(1740 * frac), 30, C_ACCENT);
        human(prog.bytes_done, a, sizeof(a));
        human(prog.bytes_total, b, sizeof(b));
        if (install)
            snprintf(buf, sizeof(buf), "%5.1f%%   %s of %s   installing", frac * 100.0, a, b);
        else
            snprintf(buf, sizeof(buf), "%5.1f%%   %s of %s   file %d/%d", frac * 100.0, a, b,
                     prog.files_done + (prog.files_done < prog.files_total), prog.files_total);
        gfx_text(90, 900, 3, C_TEXT, buf, 0);
        human(speed_bps, a, sizeof(a));
        if (speed_bps > 0 && prog.bytes_total > prog.bytes_done) {
            uint64_t eta = (prog.bytes_total - prog.bytes_done) / speed_bps;
            snprintf(buf, sizeof(buf), "%s/s  ETA %02d:%02d:%02d", a, (int)(eta / 3600),
                     (int)(eta / 60 % 60), (int)(eta % 60));
        } else {
            snprintf(buf, sizeof(buf), "%s/s", a);
        }
        gfx_text(1300, 900, 3, C_DIM, buf, 0);
    } else {
        gfx_text(90, 830, 3, C_DIM, "No active download.", 0);
    }
    if (active && retries > 0) {
        /* The count goes down as old failures expire. */
        if (expires_in > 0)
            snprintf(buf, sizeof(buf), "Retries %d/%d (one expires in %d:%02d)", retries,
                     MAX_TRIES, (int)(expires_in / 60), (int)(expires_in % 60));
        else
            snprintf(buf, sizeof(buf), "Retries %d/%d", retries, MAX_TRIES);
        gfx_text(90, 945, 3, C_DIM, buf, 0);
    }
    /* What comes next. */
    if (next >= 0) {
        if (pending > 1)
            snprintf(buf, sizeof(buf), "Next: %s  (+%d)", snap[next].remote, pending - 1);
        else
            snprintf(buf, sizeof(buf), "Next: %s", snap[next].remote);
        gfx_text(90, 950, 2, C_DIM, buf, 50);
    }
    if (status[0])
        gfx_text(940, 950, 2, scol, status, 56);

    /* Footer. */
    if (view == VIEW_FILES)
        gfx_text(80, 1020, 2, C_DIM,
                 "X open/queue  R2 install .pkg  TRIANGLE queue folder  O back  "
                 "SQUARE pause current  OPTIONS refresh  R1 queue", 0);
    else
        gfx_text(80, 1020, 2, C_DIM,
                 "X pause/resume   SQUARE cancel   TRIANGLE download next   "
                 "L2/R2 move up/down   OPTIONS clear done   L1/O files", 0);
    gfx_present();
}

static void draw_message(const char *l1, const char *l2, const char *l3)
{
    gfx_clear(C_BG);
    gfx_text(80, 50, 5, C_TEXT, "P2PS", 0);
    gfx_text(80, 300, 3, C_ERR, l1, 0);
    if (l2)
        gfx_text(80, 360, 3, C_TEXT, l2, 0);
    if (l3)
        gfx_text(80, 420, 3, C_DIM, l3, 0);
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
    int hold = 0;
    uint64_t last_bytes = 0;
    uint64_t last_us = 0;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (gfx_init() != 0)
        for (;;) sceKernelUsleep(1000000);
    sceSystemServiceHideSplashScreen();
    pad_init();

    if (load_config() != 0) {
        for (;;) {
            draw_message("Set up the server first.",
                         "Edit " CONFIG_PATH " (FTP), then start the app again.",
                         "Keys: url = https://<server>   token = p2f_...   dest = folder   ca = file (optional)");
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
    pthread_create(&th, NULL, worker, NULL);
    log_line("app start, server %s", cfg_url);
    load_dir("");

    for (;;) {
        unsigned b = pad_buttons();
        unsigned pressed = b & ~prev;
        uint64_t now = sceKernelGetProcessTime();

        /* Hold Up/Down to repeat. */
        if (b & (ORBIS_PAD_BUTTON_UP | ORBIS_PAD_BUTTON_DOWN)) {
            if (++hold > 20 && hold % 3 == 0)
                pressed |= b & (ORBIS_PAD_BUTTON_UP | ORBIS_PAD_BUTTON_DOWN);
        } else {
            hold = 0;
        }
        prev = b;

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
                    qsel = qsel - ROWS < 0 ? 0 : qsel - ROWS;
                if (pressed & ORBIS_PAD_BUTTON_RIGHT)
                    qsel = qsel + ROWS >= snap_n ? snap_n - 1 : qsel + ROWS;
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
                    set_status(C_DIM, "Queued: %s", p);
                else
                    set_status(C_ERR, "The queue is full (%d items)", MAX_QUEUE);
            }
            if ((pressed & ORBIS_PAD_BUTTON_R2) && n_entries > 0) {
                char p[1024];
                child_path(entries[sel].name, p, sizeof(p));
                install_entry(p, &entries[sel]);
            }
            if ((pressed & ORBIS_PAD_BUTTON_TRIANGLE) && cwd[0]) {
                if (queue_push(cwd, -1, 0))
                    set_status(C_DIM, "Queued folder: %s", cwd);
                else
                    set_status(C_ERR, "The queue is full (%d items)", MAX_QUEUE);
            }
            if (pressed & ORBIS_PAD_BUTTON_CIRCLE)
                go_parent();
            if (pressed & ORBIS_PAD_BUTTON_SQUARE)
                queue_pause_active();
            if (pressed & ORBIS_PAD_BUTTON_OPTIONS)
                load_dir(cwd);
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
    return 0;
}
