/*
 * Platform settings for wireguard-lwip (third_party/wireguard-lwip). This
 * replaces its sample header (scripts/fetch_deps.sh removes that one).
 * The functions are in wg/wg_platform.c.
 */
#ifndef _WIREGUARD_PLATFORM_H_
#define _WIREGUARD_PLATFORM_H_

#include <stdint.h>
#include <stdlib.h>
#include <stdbool.h>

/* One peer (the server side of the tunnel). */
#define WIREGUARD_MAX_PEERS 1
/* AllowedIPs entries of that peer. */
#define WIREGUARD_MAX_SRC_IPS 16

/* Accept at most this many (valid) handshake initiations per second. */
#define MAX_INITIATIONS_PER_SECOND (2)

uint32_t wireguard_sys_now(void);
void wireguard_random_bytes(void *bytes, size_t size);
void wireguard_tai64n_now(uint8_t *output);
bool wireguard_is_under_load(void);

#endif
