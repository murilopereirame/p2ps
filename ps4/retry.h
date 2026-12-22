/* Retry counter whose entries expire: each failed try counts for `window`
 * seconds and then drops off, so the count goes down again over time. A
 * long download that fails now and then keeps going; one that fails over
 * and over in a short time gives up. Plain C, no PS4 calls (tests/retry). */
#ifndef P2PS_RETRY_H
#define P2PS_RETRY_H

#include <stdint.h>

#define RETRY_LOG_MAX 32

typedef struct {
    uint64_t at[RETRY_LOG_MAX]; /* failure times in seconds, oldest first */
    int n;
} retry_log;

void retry_reset(retry_log *r);
/* Drop failures older than `window` seconds. window 0 = never expire. */
void retry_expire(retry_log *r, uint64_t now, uint64_t window);
/* Record a failure at `now`, after expiring old ones. Returns the count. */
int retry_fail(retry_log *r, uint64_t now, uint64_t window);
/* Failures still counted at `now` (does not change r). */
int retry_count(const retry_log *r, uint64_t now, uint64_t window);
/* Seconds until the oldest counted failure expires, 0 if none or never. */
uint64_t retry_next_expiry(const retry_log *r, uint64_t now, uint64_t window);

#endif
