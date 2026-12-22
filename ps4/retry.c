#include "retry.h"

#include <string.h>

void retry_reset(retry_log *r)
{
    r->n = 0;
}

static int expired(uint64_t at, uint64_t now, uint64_t window)
{
    return window > 0 && now >= at && now - at >= window;
}

void retry_expire(retry_log *r, uint64_t now, uint64_t window)
{
    int k = 0;
    while (k < r->n && expired(r->at[k], now, window))
        k++;
    if (k > 0) {
        memmove(r->at, r->at + k, (size_t)(r->n - k) * sizeof(r->at[0]));
        r->n -= k;
    }
}

int retry_fail(retry_log *r, uint64_t now, uint64_t window)
{
    retry_expire(r, now, window);
    if (r->n == RETRY_LOG_MAX) { /* full: forget the oldest */
        memmove(r->at, r->at + 1, (size_t)(r->n - 1) * sizeof(r->at[0]));
        r->n--;
    }
    r->at[r->n++] = now;
    return r->n;
}

int retry_count(const retry_log *r, uint64_t now, uint64_t window)
{
    int k = 0;
    while (k < r->n && expired(r->at[k], now, window))
        k++;
    return r->n - k;
}

uint64_t retry_next_expiry(const retry_log *r, uint64_t now, uint64_t window)
{
    int k = 0;
    if (window == 0)
        return 0;
    while (k < r->n && expired(r->at[k], now, window))
        k++;
    if (k == r->n)
        return 0;
    return r->at[k] + window - now;
}
