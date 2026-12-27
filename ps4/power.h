/*
 * The console's power and its other apps.
 *   P5F:  ps5/power_ps5.c     P2PS: ps4/power_ps4.c
 *   tests/host/power_host.c   a stand-in on Linux
 */
#ifndef POWER_H
#define POWER_H

#include <stddef.h>

enum { POWER_REST, POWER_OFF, POWER_RESTART };

/* Rest mode: returns 0 when the console took it. Off and restart only return
 * when it did not work. -1: err says why. */
int power_set(int what, char *err, size_t errlen);

/* Is a game or an app with a screen open (also P5F's own)? */
int power_app_open(void);

/* Start an installed app or game. Returns 0, or -1 with the reason. */
int power_launch(const char *title_id, char *err, size_t errlen);

#endif
