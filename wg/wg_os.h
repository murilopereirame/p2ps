/* System sockets for the tunnel's outer UDP packets (wg_os.c). IPv4
 * addresses are uint32_t in network byte order. */
#ifndef WG_OS_H
#define WG_OS_H

#include <stddef.h>
#include <stdint.h>

/* A UDP socket bound to port (0 = any). Returns the fd or -1. */
int wg_os_udp_open(uint16_t port);
/* 0 or -1. */
int wg_os_udp_send(int fd, const void *buf, size_t len, uint32_t ip_be,
                   uint16_t port);
/* Bytes, 0 when nothing came within ~200 ms, or -1. */
int wg_os_udp_recv(int fd, void *buf, size_t len, uint32_t *ip_be,
                   uint16_t *port);
void wg_os_udp_close(int fd);

int wg_os_parse_ipv4(const char *s, uint32_t *ip_be);
/* IPv4 literal or a host name through the app's resolver. */
int wg_os_resolve(const char *host, uint32_t *ip_be, char *err, size_t errlen);
void wg_os_format_ipv4(uint32_t ip_be, char *out, size_t n);

#endif
