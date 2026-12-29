/*
 * The mounts (shared folders) of the server, and which one is open. A path
 * in another mount than the server's default one begins with
 * "mount://<name>" (p2f.h), so a path always says where it is.
 *
 * Only p2f-lib and POSIX, no console code. The same file is in P2PS and P5F.
 */
#ifndef MOUNTS_H
#define MOUNTS_H

#include "p2f.h"

/* Read them from the server. After an error the ones from before stay.
 * Returns a P2F_ code; P2F_ERR_HTTP can be a server from before mounts. */
int mounts_read(p2f_client *c);

int mounts_count(void);
const p2f_mount *mounts_get(int i);

/* The one that path is in, or -1. */
int mounts_find(const char *path);

/* Remember a mount in a file, and the one to open first: that one if it is
 * still there, else what the server says. -1: there are none. */
void mounts_save(const char *file, int i);
int mounts_first(const char *file);

/* A path for people: without the "mount://". */
const char *path_text(const char *path);

#endif
