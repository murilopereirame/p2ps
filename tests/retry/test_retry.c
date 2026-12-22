/* Desktop test for ps4/retry.c: cc -I../../ps4 test_retry.c ../../ps4/retry.c */
#include <stdio.h>
#include <stdlib.h>

#include "retry.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

int main(void)
{
    retry_log r;
    int i;

    /* Failures inside the window add up. */
    retry_reset(&r);
    CHECK(retry_fail(&r, 100, 600) == 1);
    CHECK(retry_fail(&r, 200, 600) == 2);
    CHECK(retry_fail(&r, 300, 600) == 3);
    CHECK(retry_count(&r, 300, 600) == 3);

    /* Then drop off one by one as they expire. */
    CHECK(retry_count(&r, 699, 600) == 3);
    CHECK(retry_count(&r, 700, 600) == 2);
    CHECK(retry_count(&r, 800, 600) == 1);
    CHECK(retry_count(&r, 900, 600) == 0);
    CHECK(retry_next_expiry(&r, 650, 600) == 50);
    CHECK(retry_next_expiry(&r, 900, 600) == 0);

    /* A new failure after some expired counts from what is left. */
    CHECK(retry_fail(&r, 750, 600) == 3); /* 100 gone: 200, 300, 750 */
    retry_expire(&r, 750, 600);
    CHECK(r.n == 3 && r.at[0] == 200);

    /* window 0: never expire. */
    retry_reset(&r);
    retry_fail(&r, 1, 0);
    CHECK(retry_count(&r, 1000000, 0) == 1);
    CHECK(retry_next_expiry(&r, 5, 0) == 0);

    /* Spread-out failures never reach the limit of 8. */
    retry_reset(&r);
    for (i = 0; i < 100; i++)
        CHECK(retry_fail(&r, (uint64_t)i * 200, 600) <= 3);

    /* Full log forgets the oldest instead of overflowing. */
    retry_reset(&r);
    for (i = 0; i < RETRY_LOG_MAX + 5; i++)
        retry_fail(&r, 10, 600);
    CHECK(r.n == RETRY_LOG_MAX);

    if (fails)
        return 1;
    printf("retry tests passed\n");
    return 0;
}
