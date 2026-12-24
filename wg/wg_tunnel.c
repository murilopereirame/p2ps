/* The WireGuard tunnel: lwIP + wireguard-lwip + the p2f_net hooks. */
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "lwip/opt.h"
#include "lwip/api.h"
#include "lwip/dns.h"
#include "lwip/ip_addr.h"
#include "lwip/netdb.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/sockets.h"
#include "lwip/sys.h"
#include "lwip/tcpip.h"
#include "lwip/ip4.h"

#include "wireguard.h"
#include "wireguardif.h"
#include "wg_conf.h"
#include "wg_os.h"
#include "wg_tunnel.h"

static wg_conf conf;
static struct netif wg_netif;
static int running;
static int outer_fd = -1;
static uint8_t peer_index = WIREGUARDIF_INVALID_INDEX;
static uint32_t endpoint_ip;
static char endpoint_text[300];

/* ---- Receive: system socket -> WireGuard -> lwIP ------------------------- */

static void rx_thread(void *arg)
{
    static uint8_t buf[2048];
    (void)arg;
    for (;;) {
        uint32_t ip;
        uint16_t port;
        struct pbuf *p;
        ip_addr_t from;
        int n = wg_os_udp_recv(outer_fd, buf, sizeof(buf), &ip, &port);
        if (n <= 0) {
            if (n < 0)
                sys_msleep(100);
            continue;
        }
        p = pbuf_alloc(PBUF_RAW, (u16_t)n, PBUF_RAM);
        if (!p)
            continue;
        memcpy(p->payload, buf, (size_t)n);
        ip4_addr_set_u32(&from, ip);
        LOCK_TCPIP_CORE();
        wireguardif_network_rx(wg_netif.state, NULL, p, &from, port);  /* frees p */
        UNLOCK_TCPIP_CORE();
    }
}

/* ---- p2f_net hooks ------------------------------------------------------ */

static int net_resolve(void *ctx, const char *host, p2f_addr *out, int max,
                       char *err, size_t errlen)
{
    ip_addr_t a;
    uint32_t lit;
    (void)ctx;
    (void)max;
    (void)err;
    (void)errlen;
    if (wg_os_parse_ipv4(host, &lit) == 0 || !conf.dns)
        return P2F_NET_PASS;        /* literal, or no DNS in the tunnel */
    if (netconn_gethostbyname(host, &a) != ERR_OK)
        return P2F_NET_PASS;        /* not known inside: try the normal DNS */
    lit = ip4_addr_get_u32(&a);
    memset(out, 0, sizeof(*out));
    out->family = 4;
    memcpy(out->ip, &lit, 4);
    return 1;
}

static int net_connect(void *ctx, const p2f_addr *addr, uint16_t port,
                       int timeout_ms, char *err, size_t errlen)
{
    struct sockaddr_in a;
    uint32_t dst;
    int fd, one = 1;
    (void)ctx;
    if (addr->family != 4)
        return P2F_NET_PASS;        /* the tunnel is IPv4 only */
    memcpy(&dst, addr->ip, 4);
    if (!wg_conf_allows(&conf, dst))
        return P2F_NET_PASS;        /* not routed into the tunnel */

    {   /* lwIP has no route until the handshake is done: wait for it. */
        u32_t start = sys_now();
        u32_t limit = (timeout_ms > 0 && timeout_ms < 15000) ? (u32_t)timeout_ms : 15000;
        while (wg_tunnel_status(NULL, 0) != 1) {
            if (sys_now() - start >= limit) {
                snprintf(err, errlen, "no WireGuard handshake with %s", endpoint_text);
                return -1;
            }
            sys_msleep(50);
        }
    }

    fd = lwip_socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        snprintf(err, errlen, "tunnel socket failed");
        return -1;
    }
    if (timeout_ms > 0) {
        struct timeval tv;
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        lwip_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        lwip_setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    }
    lwip_setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    memset(&a, 0, sizeof(a));
    a.sin_len = sizeof(a);
    a.sin_family = AF_INET;
    a.sin_port = lwip_htons(port);
    a.sin_addr.s_addr = dst;
    if (lwip_connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        lwip_close(fd);
        snprintf(err, errlen, "through WireGuard (errno %d)", errno);
        return -1;
    }
    return fd;
}

static long net_send(void *ctx, int h, const void *buf, size_t len)
{
    (void)ctx;
    return (long)lwip_send(h, buf, len, 0);
}

static long net_recv(void *ctx, int h, void *buf, size_t len)
{
    (void)ctx;
    return (long)lwip_recv(h, buf, len, 0);
}

static void net_close(void *ctx, int h)
{
    (void)ctx;
    lwip_close(h);
}

static const p2f_net tunnel_net = {
    NULL, net_resolve, net_connect, net_send, net_recv, net_close
};

const p2f_net *wg_tunnel_net(void)
{
    return running ? &tunnel_net : NULL;
}

/* ---- Start -------------------------------------------------------------- */

static void tcpip_ready(void *arg)
{
    sys_sem_signal((sys_sem_t *)arg);
}

static int decode_key(const char *b64, uint8_t out[32])
{
    size_t n = 32;
    return wireguard_base64_decode(b64, out, &n) && n == 32 ? 0 : -1;
}

int wg_tunnel_start(const char *conf_path, char *err, size_t errlen)
{
    static uint8_t psk[32];
    struct wireguardif_init_data init;
    struct wireguardif_peer peer;
    ip4_addr_t addr, mask, gw;
    sys_sem_t ready;
    char why[256] = "";
    uint8_t key[32];
    err_t rc;
    int i;

    if (running)
        return 0;
    if (wg_conf_load(conf_path, &conf, err, errlen) != 0)
        return -1;
    if (decode_key(conf.private_key, key) != 0) {
        snprintf(err, errlen, "%s: PrivateKey is not a WireGuard key", conf_path);
        return -1;
    }
    if (decode_key(conf.public_key, key) != 0) {
        snprintf(err, errlen, "%s: the peer's PublicKey is not a WireGuard key", conf_path);
        return -1;
    }
    if (conf.preshared_key[0] && decode_key(conf.preshared_key, psk) != 0) {
        snprintf(err, errlen, "%s: PresharedKey is not a WireGuard key", conf_path);
        return -1;
    }
    if (wg_os_resolve(conf.endpoint_host, &endpoint_ip, why, sizeof(why)) != 0) {
        snprintf(err, errlen, "cannot resolve the WireGuard endpoint %s%s%s%s",
                 conf.endpoint_host, why[0] ? " (" : "", why, why[0] ? ")" : "");
        return -1;
    }
    {
        char ip[16];
        wg_os_format_ipv4(endpoint_ip, ip, sizeof(ip));
        snprintf(endpoint_text, sizeof(endpoint_text), "%s:%u", ip,
                 conf.endpoint_port);
    }
    outer_fd = wg_os_udp_open(conf.listen_port);
    if (outer_fd < 0) {
        snprintf(err, errlen, "cannot open a UDP socket for WireGuard");
        return -1;
    }

    if (sys_sem_new(&ready, 0) != ERR_OK) {
        snprintf(err, errlen, "out of memory");
        return -1;
    }
    tcpip_init(tcpip_ready, &ready);
    sys_sem_wait(&ready);
    sys_sem_free(&ready);
    wireguardif_set_outer_socket(outer_fd);

    LOCK_TCPIP_CORE();
    memset(&init, 0, sizeof(init));
    init.private_key = conf.private_key;
    init.listen_port = conf.listen_port;
    ip4_addr_set_u32(&addr, conf.address);
    ip4_addr_set_u32(&mask, 0xffffffffu);   /* everything goes to the peer */
    ip4_addr_set_zero(&gw);
    if (!netif_add(&wg_netif, &addr, &mask, &gw, &init, wireguardif_init, ip_input)) {
        UNLOCK_TCPIP_CORE();
        snprintf(err, errlen, "%s: the WireGuard keys are not valid", conf_path);
        return -1;
    }
    if (conf.mtu > 0)
        wg_netif.mtu = (u16_t)conf.mtu;
    netif_set_default(&wg_netif);
    netif_set_up(&wg_netif);

    wireguardif_peer_init(&peer);
    peer.public_key = conf.public_key;
    peer.preshared_key = conf.preshared_key[0] ? psk : NULL;
    ip4_addr_set_u32(&peer.allowed_ip, conf.allowed[0].ip);
    ip4_addr_set_u32(&peer.allowed_mask, conf.allowed[0].mask);
    ip4_addr_set_u32(&peer.endpoint_ip, endpoint_ip);
    peer.endport_port = conf.endpoint_port;
    peer.keep_alive = (u16_t)(conf.keepalive > 0 ? conf.keepalive : 0);
    rc = wireguardif_add_peer(&wg_netif, &peer, &peer_index);
    for (i = 1; rc == ERR_OK && i < conf.n_allowed; i++) {
        ip_addr_t ip, m;
        ip4_addr_set_u32(&ip, conf.allowed[i].ip);
        ip4_addr_set_u32(&m, conf.allowed[i].mask);
        rc = wireguardif_add_allowed_ip(&wg_netif, peer_index, &ip, &m);
    }
    if (rc == ERR_OK)
        rc = wireguardif_connect(&wg_netif, peer_index);
    if (conf.dns) {
        ip_addr_t d;
        ip4_addr_set_u32(&d, conf.dns);
        dns_setserver(0, &d);
    }
    UNLOCK_TCPIP_CORE();
    if (rc != ERR_OK) {
        snprintf(err, errlen, "%s: the peer could not be added (error %d)", conf_path, rc);
        return -1;
    }

    if (!sys_thread_new("wg-rx", rx_thread, NULL, 64 * 1024, 0)) {
        snprintf(err, errlen, "cannot start the WireGuard thread");
        return -1;
    }
    running = 1;
    return 0;
}

/* ---- Status ------------------------------------------------------------- */

int wg_tunnel_status(char *out, size_t n)
{
    struct wireguard_device *dev;
    int up = 0;
    uint32_t since = 0;
    char ip[16];

    if (!running) {
        if (out && n)
            snprintf(out, n, "WireGuard off");
        return -1;
    }
    LOCK_TCPIP_CORE();
    dev = (struct wireguard_device *)wg_netif.state;
    if (dev) {
        struct wireguard_peer *p = &dev->peers[0];
        up = p->valid && (p->curr_keypair.valid || p->prev_keypair.valid);
        if (up && p->last_rx)
            since = (sys_now() - p->last_rx) / 1000;
    }
    UNLOCK_TCPIP_CORE();
    if (out && n) {
        wg_os_format_ipv4(conf.address, ip, sizeof(ip));
        if (up)
            snprintf(out, n, "WireGuard up: %s via %s (last packet %us ago)", ip,
                     endpoint_text, (unsigned)since);
        else
            snprintf(out, n, "WireGuard: connecting to %s", endpoint_text);
    }
    return up ? 1 : 0;
}
