CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -Werror

test: test_retry
	./test_retry

test_retry: test_retry.c ../../ps4/retry.c ../../ps4/retry.h
	$(CC) $(CFLAGS) -I../../ps4 -o $@ test_retry.c ../../ps4/retry.c

clean:
	rm -f test_retry

.PHONY: test clean
