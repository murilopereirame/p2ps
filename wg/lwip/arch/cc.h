/* lwIP compiler/platform glue for POSIX-like systems (PS4, Linux, macOS). */
#ifndef LWIP_ARCH_CC_H
#define LWIP_ARCH_CC_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/time.h>   /* struct timeval for SO_RCVTIMEO */

/* errno and its values come from the system. */
#define LWIP_ERRNO_STDINCLUDE 1
#define LWIP_ERRNO_INCLUDE <errno.h>

#ifndef BYTE_ORDER
#define BYTE_ORDER LITTLE_ENDIAN
#endif

#define LWIP_PLATFORM_DIAG(x)   do { printf x; } while (0)
#define LWIP_PLATFORM_ASSERT(x) do { fprintf(stderr, "lwip: %s (%s:%d)\n", x, __FILE__, __LINE__); abort(); } while (0)

uint32_t wg_rand32(void);
#define LWIP_RAND() ((u32_t)wg_rand32())

#endif
