/*
 * See stream.h.
 *
 * The file is a row of pieces (p2f_file). A fixed number of buffers holds
 * the pieces that are wanted now: the ones the reader's open requests are
 * at, and the ones that follow. A few threads fetch them; a finished piece
 * makes the readers go on, and a piece that nobody wants any more gives its
 * buffer to the next one.
 */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include "p2f_platform.h"
#include "stream.h"

#ifndef STREAM_MEMORY
#define STREAM_MEMORY (128 * 1024 * 1024)
#endif
#define FETCHERS      4
#define MAX_RUN       (32 * 1024 * 1024)  /* bytes in one request to the server */
#define MIN_SLOTS     2
#define MAX_SLOTS     256
#define MAX_READERS   8
#define IDLE_MS       30000
#define THREAD_STACK  (1024 * 1024)

/* A closed connection must not end the app with SIGPIPE. Linux has a flag
 * for send(); the consoles (FreeBSD) a socket option, which the OpenOrbis
 * headers do not name. */
#if defined(__linux__)
#define SEND_FLAGS MSG_NOSIGNAL
#else
#define SEND_FLAGS 0
#define OPT_NOSIGPIPE 0x0800
#endif

enum { S_EMPTY, S_FETCHING, S_READY };

typedef struct {
    size_t piece;
    int state;
    int pins;        /* readers that are copying from buf */
    uint8_t *buf;
} slot;

typedef struct {
    int used;        /* the thread has to be joined */
    int done;        /* the thread is at its end */
    int fd;
    pthread_t th;
    stream *s;
    int active;      /* a request is being answered */
    int waiting;     /* for a piece from the server */
    size_t at, last; /* the piece it is at, the last one it needs */
} reader;

struct stream {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    p2f_file *file;
    p2f_client *(*new_client)(void);
    uint64_t size;
    size_t piece_size, pieces;

    slot slots[MAX_SLOTS];
    int nslots, run;
    size_t cursor;   /* where the reader is expected to go on */

    reader readers[MAX_READERS + 1];  /* the last one is stream_read's */
    pthread_t fetchers[FETCHERS], acceptor;
    int nfetchers, accepting;
    int listen_fd, quit;
    stream_address addr;
    char url[128];

    uint64_t fail_ms;
    stream_stats st;
};

/* ---- Which pieces to have (with the lock held) ------------------------- */

static slot *find_slot(stream *s, size_t piece)
{
    int i;
    for (i = 0; i < s->nslots; i++)
        if (s->slots[i].state != S_EMPTY && s->slots[i].piece == piece)
            return &s->slots[i];
    return NULL;
}

static int listed(const size_t *list, int n, size_t piece)
{
    int i;
    for (i = 0; i < n; i++)
        if (list[i] == piece)
            return 1;
    return 0;
}

/*
 * The wanted pieces, most urgent first, at most one per buffer. First the
 * piece that each request is at, then the one after it, and so on: up to
 * the end of a request, and past it only from the cursor on. A short look
 * at the end of the file so does not make us read ahead there.
 */
static int wanted(const stream *s, size_t *list)
{
    int n = 0, more = 1, i;
    size_t d;
    for (d = 0; more && n < s->nslots; d++) {
        more = 0;
        for (i = 0; i <= MAX_READERS && n < s->nslots; i++) {
            const reader *r = &s->readers[i];
            if (r->active && d <= r->last - r->at) {
                more = 1;
                if (!listed(list, n, r->at + d))
                    list[n++] = r->at + d;
            }
        }
        if (s->cursor + d < s->pieces && n < s->nslots) {
            more = 1;
            if (!listed(list, n, s->cursor + d))
                list[n++] = s->cursor + d;
        }
    }
    return n;
}

/* One request to the server. Its thread owns the slots until their pieces
 * are ready; after that they can already belong to somebody else. */
typedef struct {
    stream *s;
    size_t first;
    int count, ready;       /* the pieces get ready in order */
    slot *slots[MAX_SLOTS];
    uint8_t *bufs[MAX_SLOTS];
} request;

/* The next pieces to fetch with one request. Returns how many. */
static int claim(stream *s, request *q)
{
    size_t list[MAX_SLOTS];
    int n = wanted(s, list), i, j;

    q->s = s;
    q->count = q->ready = 0;
    for (i = 0; i < n && find_slot(s, list[i]); i++)
        ;
    if (i == n)
        return 0;
    q->first = list[i];
    while (q->count < s->run) {
        size_t piece = q->first + (size_t)q->count;
        if (!listed(list, n, piece) || find_slot(s, piece))
            break;
        for (j = 0; j < s->nslots; j++) {
            const slot *b = &s->slots[j];
            if (b->state == S_EMPTY ||
                (b->state == S_READY && !b->pins && !listed(list, n, b->piece)))
                break;
        }
        if (j == s->nslots)
            break;
        s->slots[j].state = S_FETCHING;
        s->slots[j].piece = piece;
        q->slots[q->count] = &s->slots[j];
        q->bufs[q->count++] = s->slots[j].buf;
    }
    return q->count;
}

/* ---- Fetching ---------------------------------------------------------- */

static int on_piece(void *user, size_t index, size_t bytes, int ready)
{
    request *q = user;
    stream *s = q->s;
    int stop;
    pthread_mutex_lock(&s->lock);
    s->st.fetched += bytes;
    stop = s->quit;
    if (ready) {
        size_t list[MAX_SLOTS];
        q->slots[q->ready++]->state = S_READY;
        pthread_cond_broadcast(&s->changed);
        /* The reader jumped: do not fetch the rest of this request. */
        if (!listed(list, wanted(s, list), index + 1))
            stop = 1;
    }
    pthread_mutex_unlock(&s->lock);
    return stop;
}

static void *fetcher(void *arg)
{
    stream *s = arg;
    p2f_client *c = s->new_client();
    int streak = 0;

    pthread_mutex_lock(&s->lock);
    if (!c) {
        s->st.fatal = 1;
        snprintf(s->st.error, sizeof(s->st.error), "bad server url");
        pthread_cond_broadcast(&s->changed);
    }
    while (!s->quit && !s->st.fatal) {
        request q;
        uint64_t began;
        int rc, wait = 0;

        if (claim(s, &q) == 0) {
            pthread_cond_wait(&s->changed, &s->lock);
            continue;
        }
        pthread_mutex_unlock(&s->lock);
        began = p2f_platform_now_ms();
        rc = p2f_file_fetch(c, s->file, q.first, (size_t)q.count, q.bufs, IDLE_MS,
                            on_piece, &q);
        pthread_mutex_lock(&s->lock);

        /* What did not come is free for the next try, by any thread. */
        while (q.ready < q.count)
            q.slots[q.ready++]->state = S_EMPTY;
        if (rc == P2F_OK || rc == P2F_ERR_ABORT) {
            streak = 0;
        } else {
            /* One outage breaks all connections at once: count it once. */
            if (s->st.failures == 0 || began > s->fail_ms) {
                s->st.failures++;
                s->fail_ms = p2f_platform_now_ms();
            }
            snprintf(s->st.error, sizeof(s->st.error), "%s", p2f_last_error(c));
            if (!p2f_is_retryable(rc))
                s->st.fatal = 1;
            wait = streak < 4 ? 2000 << streak : 30000;
            streak++;
        }
        pthread_cond_broadcast(&s->changed);
        while (wait > 0 && !s->quit && !s->st.fatal) {
            pthread_mutex_unlock(&s->lock);
            p2f_platform_sleep_ms(100);
            wait -= 100;
            pthread_mutex_lock(&s->lock);
        }
    }
    pthread_mutex_unlock(&s->lock);
    if (c)
        p2f_client_free(c);
    return NULL;
}

/* ---- Reading ----------------------------------------------------------- */

/*
 * Give the bytes a..b (inclusive) to put, in order, as they get ready.
 * Returns 0, or -1 when put or stop says so or the stream ends.
 */
static int read_range(stream *s, reader *r, uint64_t a, uint64_t b,
                      int (*put)(void *user, const uint8_t *p, size_t n), void *user,
                      int (*stop)(void))
{
    int rc = 0;

    pthread_mutex_lock(&s->lock);
    r->at = (size_t)(a / s->piece_size);
    r->last = (size_t)(b / s->piece_size);
    r->active = 1;
    pthread_cond_broadcast(&s->changed);
    while (a <= b && rc == 0) {
        size_t from = (size_t)(a - (uint64_t)r->at * s->piece_size);
        size_t n = s->piece_size - from;
        slot *w = find_slot(s, r->at);

        if (s->quit || s->st.fatal || (stop && stop())) {
            rc = -1;
            break;
        }
        if (!w || w->state != S_READY) {
            r->waiting = 1;
            if (stop) {  /* it has to be asked again: do not sleep for long */
                pthread_mutex_unlock(&s->lock);
                p2f_platform_sleep_ms(20);
                pthread_mutex_lock(&s->lock);
            } else {
                pthread_cond_wait(&s->changed, &s->lock);
            }
            continue;
        }
        r->waiting = 0;
        if (n > b - a + 1)
            n = (size_t)(b - a + 1);
        w->pins++;
        pthread_mutex_unlock(&s->lock);
        rc = put(user, w->buf + from, n);
        pthread_mutex_lock(&s->lock);
        w->pins--;
        a += n;
        if (from + n == s->piece_size) {  /* done with this piece */
            s->cursor = r->at + 1;
            if (a <= b)
                r->at++;
        }
        pthread_cond_broadcast(&s->changed);
    }
    r->active = r->waiting = 0;
    pthread_cond_broadcast(&s->changed);
    pthread_mutex_unlock(&s->lock);
    return rc;
}

static int put_copy(void *user, const uint8_t *p, size_t n)
{
    uint8_t **to = user;
    memcpy(*to, p, n);
    *to += n;
    return 0;
}

int stream_read(stream *s, uint64_t off, void *buf, size_t len, int (*stop)(void))
{
    uint8_t *to = buf;
    if (off > s->size || len > s->size - off)
        return -1;
    if (len == 0)
        return 0;
    return read_range(s, &s->readers[MAX_READERS], off, off + len - 1, put_copy, &to, stop);
}

/* ---- The HTTP server ---------------------------------------------------- */

static int send_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len > 256 * 1024 ? 256 * 1024 : len, SEND_FLAGS);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int put_socket(void *user, const uint8_t *p, size_t n)
{
    reader *r = user;
    stream *s = r->s;
    while (n > 0) {
        size_t part = n > 256 * 1024 ? 256 * 1024 : n;
        if (send_all(r->fd, p, part) != 0)
            return -1;
        p += part;
        n -= part;
        pthread_mutex_lock(&s->lock);
        s->st.sent += part;
        pthread_mutex_unlock(&s->lock);
    }
    return 0;
}

/* The value of a header in the request, or NULL. Ends at the line's end. */
static const char *header(const char *req, const char *name)
{
    size_t n = strlen(name);
    const char *p = req;
    while ((p = strstr(p, "\r\n")) != NULL) {
        p += 2;
        if (strncasecmp(p, name, n) == 0 && p[n] == ':') {
            p += n + 1;
            while (*p == ' ')
                p++;
            return p;
        }
    }
    return NULL;
}

/* "bytes=a-b", "bytes=a-" or "bytes=-n". 1 = a range, 0 = the whole file,
 * -1 = outside the file. */
static int parse_range(const char *v, uint64_t size, uint64_t *a, uint64_t *b)
{
    char *end;
    *a = 0;
    *b = size - 1;
    if (!v || strncasecmp(v, "bytes=", 6) != 0)
        return 0;
    v += 6;
    if (*v == '-') {
        uint64_t n = strtoull(v + 1, &end, 10);
        if (end == v + 1)
            return 0;
        if (n == 0)
            return -1;
        *a = n < size ? size - n : 0;
        return 1;
    }
    *a = strtoull(v, &end, 10);
    if (end == v || *end != '-')
        return 0;
    if (end[1] >= '0' && end[1] <= '9')
        *b = strtoull(end + 1, NULL, 10);
    if (*b >= size)
        *b = size - 1;
    return *a > *b ? -1 : 1;
}

/* Answer one request. Returns 1 to keep the connection. */
static int answer(reader *r, char *req)
{
    stream *s = r->s;
    char head[512], *path, *end;
    const char *conn = header(req, "Connection");
    int is_head = strncmp(req, "HEAD ", 5) == 0, range, n, keep;
    size_t plen = strlen(s->addr.path);
    uint64_t a, b;

    if (!is_head && strncmp(req, "GET ", 4) != 0) {
        const char *no = "HTTP/1.1 405 Method Not Allowed\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        send_all(r->fd, no, strlen(no));
        return 0;
    }
    path = strchr(req, ' ') + 1;
    end = strpbrk(path, " \r");
    keep = end && strncmp(end, " HTTP/1.1", 9) == 0 && !(conn && strncasecmp(conn, "close", 5) == 0);
    /* The path is secret, so that nothing else reads the file here. The
     * installer may add a query to it. */
    if (strncmp(path, s->addr.path, plen) != 0 || (path[plen] != ' ' && path[plen] != '?')) {
        const char *no = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        send_all(r->fd, no, strlen(no));
        return 0;
    }
    range = parse_range(header(req, "Range"), s->size, &a, &b);
    if (range < 0) {
        n = snprintf(head, sizeof(head),
                     "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */%llu\r\n"
                     "Content-Length: 0\r\n%s\r\n",
                     (unsigned long long)s->size, keep ? "" : "Connection: close\r\n");
        return send_all(r->fd, head, (size_t)n) == 0 && keep;
    }
    n = snprintf(head, sizeof(head),
                 "HTTP/1.1 %s\r\nContent-Type: application/octet-stream\r\n"
                 "Accept-Ranges: bytes\r\nContent-Length: %llu\r\n",
                 range ? "206 Partial Content" : "200 OK", (unsigned long long)(b - a + 1));
    if (range)
        n += snprintf(head + n, sizeof(head) - (size_t)n, "Content-Range: bytes %llu-%llu/%llu\r\n",
                      (unsigned long long)a, (unsigned long long)b, (unsigned long long)s->size);
    n += snprintf(head + n, sizeof(head) - (size_t)n, "%s\r\n", keep ? "" : "Connection: close\r\n");
    if (send_all(r->fd, head, (size_t)n) != 0)
        return 0;
    if (is_head)
        return keep;
    return read_range(s, r, a, b, put_socket, r, NULL) == 0 && keep;
}

static void *serve(void *arg)
{
    reader *r = arg;
    stream *s = r->s;
    char req[8192], *end;
    size_t len = 0;
    int keep = 1;

    while (keep) {
        req[len] = '\0';
        while (!(end = strstr(req, "\r\n\r\n"))) {
            ssize_t n = len + 1 < sizeof(req) ? recv(r->fd, req + len, sizeof(req) - 1 - len, 0) : 0;
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                goto out;
            len += (size_t)n;
            req[len] = '\0';
        }
        end[2] = '\0';  /* keep the last line's end for header() */
        keep = answer(r, req);
        end += 4;       /* a request that came right after this one */
        len -= (size_t)(end - req);
        memmove(req, end, len);
    }
out:
    pthread_mutex_lock(&s->lock);
    close(r->fd);
    r->fd = -1;
    r->done = 1;
    pthread_mutex_unlock(&s->lock);
    return NULL;
}

static int start_thread(pthread_t *th, void *(*fn)(void *), void *arg)
{
    pthread_attr_t attr;
    int rc;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, THREAD_STACK);  /* TLS needs some */
    rc = pthread_create(th, &attr, fn, arg);
    pthread_attr_destroy(&attr);
    return rc;
}

static void *acceptor(void *arg)
{
    stream *s = arg;
    for (;;) {
        int fd = accept(s->listen_fd, NULL, NULL), i, quit;
        reader *r = NULL;

        pthread_mutex_lock(&s->lock);
        quit = s->quit;
        for (i = 0; !quit && fd >= 0 && i < MAX_READERS && !r; i++) {
            reader *q = &s->readers[i];
            if (q->used && q->done) {
                pthread_join(q->th, NULL);  /* it has nothing left to do */
                q->used = 0;
            }
            if (!q->used)
                r = q;
        }
        if (r) {
#ifdef OPT_NOSIGPIPE
            int one = 1;
            setsockopt(fd, SOL_SOCKET, OPT_NOSIGPIPE, &one, sizeof(one));
#endif
            r->s = s;
            r->fd = fd;
            r->done = r->active = r->waiting = 0;
            r->used = start_thread(&r->th, serve, r) == 0;
        }
        if (fd >= 0 && (!r || !r->used))
            close(fd);
        pthread_mutex_unlock(&s->lock);
        if (quit)
            return NULL;
        if (fd < 0)
            p2f_platform_sleep_ms(100);
    }
}

static void loopback(struct sockaddr_in *a, int port)
{
    memset(a, 0, sizeof(*a));
#if !defined(__linux__)
    a->sin_len = sizeof(*a);
#endif
    a->sin_family = AF_INET;
    a->sin_port = htons((uint16_t)port);
    a->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
}

/* Listen on the port (0: any free one) and keep it in s->addr. */
static int open_listener(stream *s, int port)
{
    struct sockaddr_in a;
    socklen_t len = sizeof(a);
    int one = 1;

    s->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (s->listen_fd < 0)
        return -1;
    /* So that the port can be taken again while old connections to it are
     * still closing. Both the old socket and the new one need it. */
    setsockopt(s->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    loopback(&a, port);
    if (bind(s->listen_fd, (struct sockaddr *)&a, sizeof(a)) != 0 ||
        listen(s->listen_fd, MAX_READERS) != 0 ||
        getsockname(s->listen_fd, (struct sockaddr *)&a, &len) != 0) {
        close(s->listen_fd);
        s->listen_fd = -1;
        return -1;
    }
    s->addr.port = ntohs(a.sin_port);
    return 0;
}

static int start_server(stream *s, const stream_address *address)
{
    uint8_t rnd[16];
    int i, again = -1;

    for (i = 0; address && again != 0 && i < 10; i++) {
        if (i > 0)
            p2f_platform_sleep_ms(500);
        again = open_listener(s, address->port);
    }
    if (again == 0) {
        s->addr = *address;
    } else {
        if (p2f_platform_random(rnd, sizeof(rnd)) != 0)
            return -1;
        s->addr.path[0] = '/';
        for (i = 0; i < 16; i++)
            snprintf(s->addr.path + 1 + i * 2, 3, "%02x", rnd[i]);
        strcat(s->addr.path, "/package.pkg");
        if (open_listener(s, 0) != 0)
            return -1;
    }
    snprintf(s->url, sizeof(s->url), "http://127.0.0.1:%d%s", s->addr.port, s->addr.path);
    s->accepting = start_thread(&s->acceptor, acceptor, s) == 0;
    return s->accepting ? 0 : -1;
}

/* ---- Open and close ----------------------------------------------------- */

int stream_open(stream **out, p2f_client *(*new_client)(void), const char *remote,
                const p2f_download_opts *opts, const stream_address *address,
                char *err, size_t errlen)
{
    stream *s = calloc(1, sizeof(*s));
    p2f_client *c = new_client();
    int rc, want, i;

    *out = NULL;
    if (!s || !c) {
        free(s);
        p2f_client_free(c);
        snprintf(err, errlen, "out of memory");
        return P2F_ERR_NOMEM;
    }
    pthread_mutex_init(&s->lock, NULL);
    pthread_cond_init(&s->changed, NULL);
    s->listen_fd = -1;
    s->new_client = new_client;

    rc = p2f_file_open(c, remote, opts, &s->file);
    if (rc != P2F_OK) {
        snprintf(err, errlen, "%s", p2f_last_error(c));
        goto fail;
    }
    s->st.size = s->size = (uint64_t)p2f_file_size(s->file);
    s->piece_size = (size_t)p2f_file_piece_size(s->file);
    s->pieces = p2f_file_piece_count(s->file);
    if (s->size == 0) {
        snprintf(err, errlen, "the file is empty");
        rc = P2F_ERR_ARG;
        goto fail;
    }

    want = (int)(STREAM_MEMORY / s->piece_size);
    if (want < MIN_SLOTS)
        want = MIN_SLOTS;
    if (want > MAX_SLOTS)
        want = MAX_SLOTS;
    if ((size_t)want > s->pieces)
        want = (int)s->pieces;
    for (i = 0; i < want && (s->slots[i].buf = malloc(s->piece_size)) != NULL; i++)
        s->nslots++;
    /* Not as much memory as that: leave half of it to the rest of the app. */
    while (s->nslots < want && s->nslots > i / 2)
        free(s->slots[--s->nslots].buf);
    if (s->nslots < want && s->nslots < MIN_SLOTS) {
        snprintf(err, errlen, "out of memory");
        rc = P2F_ERR_NOMEM;
        goto fail;
    }
    s->run = (int)(MAX_RUN / s->piece_size);
    if (s->run > s->nslots / FETCHERS)
        s->run = s->nslots / FETCHERS;
    if (s->run < 1)
        s->run = 1;

    if (start_server(s, address) != 0) {
        snprintf(err, errlen, "the local server could not start (errno %d)", errno);
        rc = P2F_ERR_IO;
        goto fail;
    }
    while (s->nfetchers < FETCHERS &&
           start_thread(&s->fetchers[s->nfetchers], fetcher, s) == 0)
        s->nfetchers++;
    if (s->nfetchers == 0) {
        snprintf(err, errlen, "a thread could not start");
        rc = P2F_ERR_NOMEM;
        goto fail;
    }
    p2f_client_free(c);
    *out = s;
    return P2F_OK;

fail:
    p2f_client_free(c);
    stream_close(s);
    return rc;
}

const char *stream_url(const stream *s)
{
    return s->url;
}

void stream_get_address(const stream *s, stream_address *out)
{
    *out = s->addr;
}

void stream_get_stats(stream *s, stream_stats *out)
{
    int i;
    pthread_mutex_lock(&s->lock);
    *out = s->st;
    out->waiting = 0;
    for (i = 0; i < MAX_READERS; i++)
        out->waiting |= s->readers[i].waiting;
    pthread_mutex_unlock(&s->lock);
}

void stream_close(stream *s)
{
    int i;
    if (!s)
        return;
    pthread_mutex_lock(&s->lock);
    s->quit = 1;
    pthread_cond_broadcast(&s->changed);
    pthread_mutex_unlock(&s->lock);

    if (s->accepting) {  /* wake accept() */
        struct sockaddr_in a;
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        loopback(&a, s->addr.port);
        connect(fd, (struct sockaddr *)&a, sizeof(a));
        pthread_join(s->acceptor, NULL);
        close(fd);
    }
    if (s->listen_fd >= 0)
        close(s->listen_fd);
    pthread_mutex_lock(&s->lock);
    for (i = 0; i < MAX_READERS; i++)
        if (s->readers[i].used && s->readers[i].fd >= 0)
            shutdown(s->readers[i].fd, SHUT_RDWR);
    pthread_mutex_unlock(&s->lock);
    for (i = 0; i < MAX_READERS; i++)
        if (s->readers[i].used)
            pthread_join(s->readers[i].th, NULL);
    for (i = 0; i < s->nfetchers; i++)
        pthread_join(s->fetchers[i], NULL);

    for (i = 0; i < s->nslots; i++)
        free(s->slots[i].buf);
    p2f_file_close(s->file);
    pthread_cond_destroy(&s->changed);
    pthread_mutex_destroy(&s->lock);
    free(s);
}
