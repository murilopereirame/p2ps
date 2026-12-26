/*
 * The console's own package installer, which reads the package from a URL.
 * One install at a time.
 *   P5F:  ps5/install_ps5.c     P2PS: ps4/install_ps4.c
 *   tests/host/install_host.c   a stand-in on Linux
 */
#ifndef INSTALL_H
#define INSTALL_H

#include <stddef.h>
#include <stdint.h>

#include "pkg.h"

/* Ask the console to install the package at url. name is for its download
 * list. stop is asked while the console does not answer. Returns 0 when the
 * console took it, or -1 with the reason in err. */
int install_start(const char *url, const pkg_info *pkg, const char *name,
                  int (*stop)(void), char *err, size_t errlen);

enum {
    INSTALL_UNKNOWN,  /* the console says nothing about it */
    INSTALL_RUNNING,
    INSTALL_DONE,
    INSTALL_FAILED    /* err says why */
};

/* How the install goes. all_read: the console has read the whole package,
 * so a "done" is about this install, not about an older copy of the game. */
int install_poll(int all_read, char *err, size_t errlen);

/* Bytes free where the console puts games, or -1 if it does not say. */
int64_t install_free_space(void);

/* Stop the install and take it off the console's list. */
void install_cancel(void);

#endif
