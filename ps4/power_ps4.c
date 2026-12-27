/*
 * power.h on the PS4: libSceSystemService and libSceSystemStateMgr.
 *
 * The toolchain only has the names of these functions. What they take is as
 * other PS4 homebrew uses them (ps4-playtime-guard, ps4-goldhen-mcp), not from
 * any documentation. A call that reports success can still do nothing, so
 * each is tried in turn, and the caller hears it when the PS4 is still on
 * after the last. The kernel's own reboot() is left out: it does not close
 * the disks first.
 *
 * The functions are looked up when they are first needed, not linked, so
 * that the app still starts on a firmware without them.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <orbis/libkernel.h>
#include <orbis/UserService.h>

#include "power.h"

#define TAKES_US 30000000   /* a PS4 that turns off is off by then */

/* How to start an app. The rest stays 0. */
typedef struct {
    uint32_t size, user, option;
    uint64_t crash_report;
    uint32_t check;
} launch_param;

/* A function of one of the libraries, or NULL. */
static void *find(const char *name)
{
    static const char *const files[] = { "libSceSystemService.sprx", "libSceSystemStateMgr.sprx",
                                         "libSceLncUtil.sprx", "libSceShellCoreUtil.sprx" };
    static int handles[4];   /* 0: not tried yet */
    size_t i;
    for (i = 0; i < 4; i++) {
        void *fn = NULL;
        if (handles[i] == 0) {
            char path[128];
            /* They are under a random folder inside an app's sandbox. */
            snprintf(path, sizeof(path), "/%s/common/lib/%s", sceKernelGetFsSandboxRandomWord(), files[i]);
            handles[i] = (int)sceKernelLoadStartModule(path, 0, NULL, 0, NULL, NULL);
            if (handles[i] <= 0) {
                snprintf(path, sizeof(path), "/system/common/lib/%s", files[i]);
                handles[i] = (int)sceKernelLoadStartModule(path, 0, NULL, 0, NULL, NULL);
            }
            if (handles[i] == 0)
                handles[i] = -1;
        }
        if (handles[i] > 0 && sceKernelDlsym(handles[i], name, &fn) == 0 && fn)
            return fn;
    }
    return NULL;
}

int power_set(int what, char *err, size_t errlen)
{
    static const struct { int what; const char *name; int arg; } ways[] = {
        { POWER_REST, "sceShellCoreUtilRequestShutdown", 2 },
        { POWER_REST, "sceSystemStateMgrEnterStandby", 0 },
        { POWER_OFF, "sceSystemStateMgrTurnOff", 0 },
        { POWER_RESTART, "sceSystemStateMgrReboot", 0 },
        { POWER_RESTART, "sceSystemServiceRequestReboot", 0 },
    };
    size_t i;

    snprintf(err, errlen, "this firmware does not have the function");
    for (i = 0; i < sizeof(ways) / sizeof(ways[0]); i++) {
        int (*fn)(int), rc;
        if (ways[i].what != what || !(fn = (int (*)(int))find(ways[i].name)))
            continue;
        rc = fn(ways[i].arg);
        if (rc != 0) {
            snprintf(err, errlen, "error %08x", (unsigned)rc);
            continue;
        }
        if (what == POWER_REST)
            return 0;
        sceKernelUsleep(TAKES_US);
        snprintf(err, errlen, "it took the request but did nothing");
    }
    return -1;
}

int power_app_open(void)
{
    return 1;   /* this app */
}

int power_launch(const char *title_id, char *err, size_t errlen)
{
    /* Not sceSystemServiceLaunchApp: on the PS4 it forgets the user. */
    int (*init)(void) = (int (*)(void))find("sceLncUtilInitialize");
    int (*fn)(const char *, char **, launch_param *) =
        (int (*)(const char *, char **, launch_param *))find("sceLncUtilLaunchApp");
    char *argv[] = { NULL };
    launch_param p;
    int rc, user = -1;

    if (!fn) {
        snprintf(err, errlen, "this firmware does not have the function");
        return -1;
    }
    if (sceUserServiceGetForegroundUser(&user) != 0) {
        snprintf(err, errlen, "nobody is logged in");
        return -1;
    }
    if (init)
        init();
    memset(&p, 0, sizeof(p));
    p.size = sizeof(p);
    p.user = (uint32_t)user;
    rc = fn(title_id, argv, &p);
    if (rc < 0) {   /* else the number of the app */
        snprintf(err, errlen, "error %08x", (unsigned)rc);
        return -1;
    }
    return 0;
}
