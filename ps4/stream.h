/*
 * Streams one remote file to a program on this console over HTTP: the
 * console's package installer reads http://127.0.0.1:<port>/<token>/... with
 * byte ranges while the file is fetched from the peer-to-file server,
 * checked and decrypted in memory. Nothing is written to the disk.
 *
 * Only p2f-lib and POSIX, no console code. The same file is in P2PS and P5F.
 */
#ifndef STREAM_H
#define STREAM_H

#include <stddef.h>
#include <stdint.h>

#include "p2f.h"

typedef struct stream stream;

typedef struct {
    uint64_t size;
    uint64_t fetched;     /* bytes that came from the server */
    uint64_t sent;        /* bytes that the reader took */
    int waiting;          /* the reader waits for bytes from the server */
    unsigned failures;    /* failed tries to reach the server so far */
    int fatal;            /* the stream cannot go on (error says why) */
    char error[256];      /* the last failure */
} stream_stats;

/* Where the reader finds the package. The path is secret. */
typedef struct {
    int port;
    char path[64];
} stream_address;

/*
 * Open the remote file and start serving it. new_client makes a client for
 * the server; it is called from several threads. opts gives the progress
 * callback while the server prepares the file. address (may be NULL) is the
 * one of an earlier stream, so that a reader of that one can go on; if it is
 * taken there is a new one (stream_get_address). Returns a P2F_ code; the
 * reason is in err.
 */
int stream_open(stream **out, p2f_client *(*new_client)(void), const char *remote,
                const p2f_download_opts *opts, const stream_address *address,
                char *err, size_t errlen);

const char *stream_url(const stream *s);
void stream_get_address(const stream *s, stream_address *out);

/* Copy len bytes at off to buf. Waits for them. stop (may be NULL) is asked
 * now and then. Returns 0, or -1 (past the end, stopped, or fatal). */
int stream_read(stream *s, uint64_t off, void *buf, size_t len, int (*stop)(void));

void stream_get_stats(stream *s, stream_stats *out);

/* Close the reader's connections and free everything. */
void stream_close(stream *s);

#endif
