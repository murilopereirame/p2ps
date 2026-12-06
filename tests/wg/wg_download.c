/*
 * Desktop test of the WireGuard tunnel: bring it up from a wg .conf, then
 * download a path from a peer-to-file server through it with p2f-lib.
 *
 *   wg_download <wg.conf> <url> <token> <remote path> <dest dir> [--direct]
 *
 * --direct skips the tunnel (to compare). Prints the tunnel status and the
 * result; exits 0 when the download completed.
 */
#include <stdio.h>
#include <string.h>

#include "p2f.h"
#include "p2f_platform.h"
#include "wg_tunnel.h"

int main(int argc, char **argv)
{
    char err[512], status[256];
    p2f_client *c;
    p2f_download_opts o;
    uint64_t t0;
    int rc, direct = argc > 6 && strcmp(argv[6], "--direct") == 0;

    if (argc < 6) {
        fprintf(stderr, "usage: %s <wg.conf> <url> <token> <remote> <dest> [--direct]\n", argv[0]);
        return 2;
    }
    if (!direct && wg_tunnel_start(argv[1], err, sizeof(err)) != 0) {
        fprintf(stderr, "tunnel: %s\n", err);
        return 1;
    }
    if (p2f_client_new(&c, argv[2], argv[3], 20000) != P2F_OK) {
        fprintf(stderr, "bad url\n");
        return 1;
    }
    if (!direct)
        p2f_client_set_net(c, wg_tunnel_net());

    memset(&o, 0, sizeof(o));
    o.verify = 1;
    o.idle_timeout_ms = 20000;
    t0 = p2f_platform_now_ms();
    rc = p2f_download_path(c, argv[4], argv[5], &o, NULL, 0);
    wg_tunnel_status(status, sizeof(status));
    printf("%s\n", status);
    if (rc != P2F_OK) {
        printf("download failed: %d %s\n", rc, p2f_last_error(c));
        return 1;
    }
    printf("download ok in %llu ms\n", (unsigned long long)(p2f_platform_now_ms() - t0));
    p2f_client_free(c);
    return 0;
}
