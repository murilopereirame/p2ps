/*
 * lwIP options for the WireGuard tunnel: one IPv4 interface (the tunnel),
 * TCP for HTTP(S) downloads and UDP for DNS, used from app threads through
 * the lwIP socket API. Tuned for one fast download at a time.
 */
#ifndef LWIPOPTS_H
#define LWIPOPTS_H

/* Threads: a tcpip thread plus the app's threads, with core locking. */
#define NO_SYS                      0
#define LWIP_TCPIP_CORE_LOCKING     1
#define SYS_LIGHTWEIGHT_PROT        1
#define LWIP_NETCONN                1
#define LWIP_SOCKET                 1
#define LWIP_COMPAT_SOCKETS         0   /* lwip_socket() etc.: no clash with */
#define LWIP_POSIX_SOCKETS_IO_NAMES 0   /* the system's own sockets          */
#define LWIP_SOCKET_SELECT          0
#define LWIP_SOCKET_POLL            0
#define LWIP_SO_RCVTIMEO            1
#define LWIP_SO_SNDTIMEO            1
#define LWIP_TIMEVAL_PRIVATE        0   /* use the system's struct timeval */
#define LWIP_NETIF_API              0
#define LWIP_DONT_PROVIDE_BYTEORDER_FUNCTIONS 1
#define TCPIP_THREAD_STACKSIZE      (256 * 1024)
#define TCPIP_THREAD_PRIO           1
#define TCPIP_MBOX_SIZE             512
#define DEFAULT_THREAD_STACKSIZE    (256 * 1024)
#define DEFAULT_TCP_RECVMBOX_SIZE   512
#define DEFAULT_UDP_RECVMBOX_SIZE   16
#define DEFAULT_RAW_RECVMBOX_SIZE   4
#define DEFAULT_ACCEPTMBOX_SIZE     4

/* Memory comes from malloc: no fixed pools to size. */
#define MEM_LIBC_MALLOC             1
#define MEMP_MEM_MALLOC             1
#define MEM_ALIGNMENT               8
#define MEMP_NUM_NETCONN            32

/* Protocols: IPv4 only, no link layer (WireGuard carries IP packets). */
#define LWIP_IPV4                   1
#define LWIP_IPV6                   0
#define LWIP_ARP                    0
#define LWIP_ETHERNET               0
#define LWIP_DHCP                   0
#define LWIP_AUTOIP                 0
#define LWIP_IGMP                   0
#define LWIP_ICMP                   1
#define LWIP_RAW                    0
#define LWIP_UDP                    1
#define LWIP_TCP                    1
#define LWIP_DNS                    1
#define DNS_MAX_SERVERS             2
#define IP_REASSEMBLY               1
#define IP_FRAG                     1

/* TCP: big window (with scaling) so a download over a long path is fast. */
#define TCP_MSS                     1380   /* WireGuard MTU 1420 - 40 */
#define LWIP_WND_SCALE              1
#define TCP_RCV_SCALE               3
#define TCP_WND                     (256 * 1024)
#define TCP_SND_BUF                 (64 * 1024)
#define TCP_SND_QUEUELEN            ((4 * TCP_SND_BUF) / TCP_MSS)
#define TCP_QUEUE_OOSEQ             1
#define TCP_OOSEQ_MAX_PBUFS         256
#define LWIP_TCP_SACK_OUT           0
#define LWIP_TCP_KEEPALIVE          1
#define TCP_LISTEN_BACKLOG          0
#define PBUF_POOL_SIZE              512
#define PBUF_POOL_BUFSIZE           1600

/* The tunnel authenticates every packet: skip checking TCP/UDP/IP sums. */
#define CHECKSUM_CHECK_IP           0
#define CHECKSUM_CHECK_UDP          0
#define CHECKSUM_CHECK_TCP          0
#define CHECKSUM_CHECK_ICMP         0

#define LWIP_NETIF_STATUS_CALLBACK  0
#define LWIP_NETIF_LINK_CALLBACK    0
#define LWIP_STATS                  0
#define LWIP_DEBUG                  0

#endif
