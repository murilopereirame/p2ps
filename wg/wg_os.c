/*
 * The outer side of the tunnel: the WireGuard UDP packets go over the
 * system's own sockets. This file uses only system headers (no lwIP), so
 * the two socket APIs never meet in one file.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "p2f_platform.h"
#include "wg_os.h"

int wg_os_udp_open(uint16_t port)
{
    struct sockaddr_in a;
    struct timeval tv = { 0, 200 * 1000 };  /* recv wakes up to check stop */
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return -1;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        close(fd);
        return -1;
    }
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    {   /* Room for bursts while a download runs. */
        int sz = 4 * 1024 * 1024;
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz));
        setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));
    }
    return fd;
}

int wg_os_udp_send(int fd, const void *buf, size_t len, uint32_t ip_be,
                   uint16_t port)
{
    struct sockaddr_in a;
    ssize_t n;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = ip_be;
    do {
        n = sendto(fd, buf, len, 0, (struct sockaddr *)&a, sizeof(a));
    } while (n < 0 && errno == EINTR);
    return n == (ssize_t)len ? 0 : -1;
}

int wg_os_udp_recv(int fd, void *buf, size_t len, uint32_t *ip_be,
                   uint16_t *port)
{
    struct sockaddr_in a;
    socklen_t alen = sizeof(a);
    ssize_t n = recvfrom(fd, buf, len, 0, (struct sockaddr *)&a, &alen);
    if (n < 0)
        return (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) ? 0 : -1;
    *ip_be = a.sin_addr.s_addr;
    *port = ntohs(a.sin_port);
    return (int)n;
}

void wg_os_udp_close(int fd)
{
    if (fd >= 0)
        close(fd);
}

int wg_os_parse_ipv4(const char *s, uint32_t *ip_be)
{
    struct in_addr a;
    if (inet_pton(AF_INET, s, &a) != 1)
        return -1;
    *ip_be = a.s_addr;
    return 0;
}

int wg_os_resolve(const char *host, uint32_t *ip_be, char *err, size_t errlen)
{
    p2f_addr a[16];
    int i, n;
    if (wg_os_parse_ipv4(host, ip_be) == 0)
        return 0;
    if (errlen)
        err[0] = '\0';
    n = p2f_platform_resolve(host, a, 16, err, errlen);
    if (n <= 0)
        return -1;
    for (i = 0; i < n; i++) {
        if (a[i].family == 4) {
            memcpy(ip_be, a[i].ip, 4);
            return 0;
        }
    }
    snprintf(err, errlen, "no IPv4 address");
    return -1;
}

void wg_os_format_ipv4(uint32_t ip_be, char *out, size_t n)
{
    const uint8_t *b = (const uint8_t *)&ip_be;
    snprintf(out, n, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
}
