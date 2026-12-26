/*
 * install.h on the PS4: libSceBgft, the console's background downloader. It
 * reads the package from the URL and installs it as it comes, like a game
 * from the store.
 *
 * The library is loaded when it is first needed, not linked, so that the
 * app still starts if that does not work on some firmware.
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <orbis/libkernel.h>
#include <orbis/UserService.h>
#include <orbis/_types/bgft.h>

#include "install.h"

#define HEAP_SIZE (1024 * 1024)

static int (*bgft_init)(OrbisBgftInitParams *);
static int (*bgft_register)(OrbisBgftDownloadParam *, int *task);
static int (*bgft_register_patch)(OrbisBgftDownloadParam *, int *task);
static int (*bgft_find)(const char *content_id, OrbisBgftTaskSubType, int *task);
static int (*bgft_start)(int task);
static int (*bgft_stop)(int task);
static int (*bgft_unregister)(int task);
static int (*bgft_progress)(int task, OrbisBgftTaskProgress *);

static int task = -1;
static int seen;     /* the console has said how far it is */
static int lost;     /* answers in a row without it */

static int load_library(void)
{
    static const struct { const char *name; void **fn; } syms[] = {
        { "sceBgftServiceIntInit", (void **)&bgft_init },
        { "sceBgftServiceIntDownloadRegisterTask", (void **)&bgft_register },
        { "sceBgftServiceIntDebugDownloadRegisterPkg", (void **)&bgft_register_patch },
        { "sceBgftServiceIntDownloadFindActiveTask", (void **)&bgft_find },
        { "sceBgftServiceDownloadStartTask", (void **)&bgft_start },
        { "sceBgftServiceDownloadStopTask", (void **)&bgft_stop },
        { "sceBgftServiceIntDownloadUnregisterTask", (void **)&bgft_unregister },
        { "sceBgftServiceDownloadGetProgress", (void **)&bgft_progress },
    };
    static int ready;
    static OrbisBgftInitParams params;
    char path[128];
    size_t i;
    int h, rc;

    if (ready)
        return 0;
    /* System libraries are under a random folder inside an app's sandbox. */
    snprintf(path, sizeof(path), "/%s/common/lib/libSceBgft.sprx", sceKernelGetFsSandboxRandomWord());
    h = (int)sceKernelLoadStartModule(path, 0, NULL, 0, NULL, NULL);
    if (h < 0)
        h = (int)sceKernelLoadStartModule("/system/common/lib/libSceBgft.sprx", 0, NULL, 0, NULL, NULL);
    if (h < 0)
        return h;
    for (i = 0; i < sizeof(syms) / sizeof(syms[0]); i++) {
        rc = sceKernelDlsym(h, syms[i].name, syms[i].fn);
        if (rc != 0 || !*syms[i].fn)
            return rc ? rc : -1;
    }
    if (!params.heap) {
        params.heap = calloc(1, HEAP_SIZE);
        params.heapSize = HEAP_SIZE;
        if (!params.heap)
            return -1;
    }
    rc = bgft_init(&params);
    ready = rc == 0;
    return rc;
}

int install_start(const char *url, const pkg_info *pkg, const char *name,
                  int (*stop)(void), char *err, size_t errlen)
{
    /* The header's content type -> the name the downloader wants. */
    const char *type = pkg->type == 0x1a ? "PS4GD" : pkg->type == 0x1b ? "PS4AC" :
                       pkg->type == 0x1c ? "PS4AL" : pkg->type == 0x1e ? "PS4DP" : NULL;
    OrbisBgftTaskSubType sub = pkg->kind == PKG_PATCH ? ORBIS_BGFT_TASK_SUB_TYPE_GAME_PATCH :
                               pkg->kind == PKG_DLC ? ORBIS_BGFT_TASK_SUB_TYPE_GAME_AC :
                                                      ORBIS_BGFT_TASK_SUB_TYPE_GAME;
    OrbisBgftDownloadParam p;
    int rc, user = 0, old = -1;

    (void)stop;
    task = -1;
    seen = lost = 0;
    if (pkg->ps5) {
        snprintf(err, errlen, "this is a PS5 package");
        return -1;
    }
    if (!type) {
        snprintf(err, errlen, "unknown package type %x", (unsigned)pkg->type);
        return -1;
    }
    rc = load_library();
    if (rc != 0) {
        snprintf(err, errlen, "the PS4 installer is not available (error %08x)", (unsigned)rc);
        return -1;
    }
    /* A task left by an install that was interrupted: its URL is gone. */
    if (bgft_find(pkg->content_id, sub, &old) == 0 && old >= 0) {
        bgft_stop(old);
        bgft_unregister(old);
    }

    sceUserServiceGetForegroundUser(&user);
    memset(&p, 0, sizeof(p));
    p.userId = user;
    p.entitlementType = 5;
    p.id = pkg->content_id;
    p.contentUrl = url;
    p.contentName = name;
    p.iconPath = "";
    p.playgoScenarioId = "0";
    p.option = ORBIS_BGFT_TASK_OPT_DISABLE_CDN_QUERY_PARAM;
    p.packageType = type;
    p.packageSubType = "";
    p.packageSize = pkg->size;
    rc = pkg->kind == PKG_PATCH ? bgft_register_patch(&p, &task) : bgft_register(&p, &task);
    if (rc != 0) {
        task = -1;
        snprintf(err, errlen, "the PS4 refused the package (error %08x)", (unsigned)rc);
        return -1;
    }
    rc = bgft_start(task);
    if (rc != 0) {
        install_cancel();
        snprintf(err, errlen, "the PS4 did not start the install (error %08x)", (unsigned)rc);
        return -1;
    }
    return 0;
}

int install_poll(int all_read, char *err, size_t errlen)
{
    OrbisBgftTaskProgress p;

    memset(&p, 0, sizeof(p));
    if (bgft_progress(task, &p) != 0) {
        /* A task that is complete goes off the list. */
        if (++lost >= 3 && seen && all_read)
            return INSTALL_DONE;
        return INSTALL_UNKNOWN;
    }
    lost = 0;
    if (p.errorResult != 0) {
        snprintf(err, errlen, "the PS4 reports error %08x", (unsigned)p.errorResult);
        return INSTALL_FAILED;
    }
    if (p.length == 0)
        return INSTALL_UNKNOWN;
    seen = 1;
    return p.transferred >= p.length ? INSTALL_DONE : INSTALL_RUNNING;
}

/* The start of the kernel's struct statfs (FreeBSD 9). The toolchain's own
 * is the one of Linux. */
typedef struct {
    uint32_t version, type;
    uint64_t flags, block_size, io_size, blocks, blocks_free;
    int64_t blocks_available;
    uint8_t rest[1024];
} kernel_statfs;

int _fstatfs(int fd, kernel_statfs *);

int64_t install_free_space(void)
{
    /* /data is on the same disk as the games (/user). */
    kernel_statfs st;
    int rc, fd = sceKernelOpen("/data", 0, 0);
    if (fd < 0)
        return -1;
    memset(&st, 0, sizeof(st));
    rc = _fstatfs(fd, &st);
    sceKernelClose(fd);
    if (rc != 0 || st.block_size == 0)
        return -1;
    return st.blocks_available > 0 ? st.blocks_available * (int64_t)st.block_size : 0;
}

void install_cancel(void)
{
    if (task >= 0) {
        bgft_stop(task);
        bgft_unregister(task);
    }
    task = -1;
}
