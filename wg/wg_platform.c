/* The platform functions that wireguard-lwip and lwIP need. */
#include <stdint.h>
#include <sys/time.h>

#include "wireguard-platform.h"
#include "crypto.h"
#include "p2f_platform.h"

uint32_t wireguard_sys_now(void)
{
    return (uint32_t)p2f_platform_now_ms();
}

void wireguard_random_bytes(void *bytes, size_t size)
{
    if (p2f_platform_random(bytes, size) != 0)
        abort();  /* never make keys from bad randomness */
}

uint32_t wg_rand32(void)
{
    uint32_t r;
    wireguard_random_bytes(&r, sizeof(r));
    return r;
}

/* TAI64N of the wall clock: the peer rejects a handshake whose timestamp is
 * not newer than the last one, so this must keep increasing across app
 * restarts. */
void wireguard_tai64n_now(uint8_t *output)
{
    static uint64_t last;
    struct timeval tv;
    uint64_t seconds, nanos, stamp;
    gettimeofday(&tv, NULL);
    seconds = 0x400000000000000aULL + (uint64_t)tv.tv_sec;
    nanos = (uint64_t)tv.tv_usec * 1000u;
    stamp = (seconds << 30) | nanos;   /* compare as one number */
    if (stamp <= last) {               /* same microsecond: still increase */
        stamp = last + 1;
        seconds = stamp >> 30;
        nanos = stamp & ((1u << 30) - 1);
    }
    last = stamp;
    U64TO8_BIG(output + 0, seconds);
    U32TO8_BIG(output + 8, (uint32_t)nanos);
}

bool wireguard_is_under_load(void)
{
    return false;
}
