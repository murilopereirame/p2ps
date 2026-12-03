/* A WireGuard config file in the usual wg-quick format (wg_conf.c). */
#ifndef WG_CONF_H
#define WG_CONF_H

#include <stddef.h>
#include <stdint.h>

#define WG_CONF_MAX_ALLOWED 16

typedef struct {
    /* [Interface] */
    char private_key[64];       /* base64 */
    uint32_t address;           /* first IPv4 Address, network byte order */
    int prefix;                 /* its /prefix (default 32) */
    uint32_t dns;               /* first IPv4 DNS, 0 if none */
    uint16_t listen_port;       /* 0: any */
    int mtu;                    /* 0: 1420 */
    /* [Peer] (exactly one) */
    char public_key[64];
    char preshared_key[64];     /* "" if none */
    char endpoint_host[256];
    uint16_t endpoint_port;
    struct { uint32_t ip, mask; } allowed[WG_CONF_MAX_ALLOWED];
    int n_allowed;
    int keepalive;              /* PersistentKeepalive seconds, 0 = off */
} wg_conf;

/* Read path. Return 0, or -1 with a reason for the user in err. IPv6
 * entries are skipped (the tunnel is IPv4). */
int wg_conf_load(const char *path, wg_conf *c, char *err, size_t errlen);

/* Is ip (network byte order) inside one of the AllowedIPs? */
int wg_conf_allows(const wg_conf *c, uint32_t ip_be);

#endif
