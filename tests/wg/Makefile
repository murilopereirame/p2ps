# Desktop build of the WireGuard tunnel + a download tool, for the tests.
# Run from the repository root: make -f tests/wg/Makefile
include wg/wg.mk

CC      ?= cc
OUT     := build/host-test
LIBP2F  := p2f-lib/build/host/libp2f.a
CFLAGS  := -O2 -g -Wall -Wno-unused-parameter -pthread $(WG_INC) -Ip2f-lib/include
OBJS    := $(patsubst %.c,$(OUT)/%.o,$(WG_SRC) tests/wg/wg_download.c)

all: $(OUT)/wg_download

$(OUT)/wg_download: $(OBJS) $(LIBP2F)
	$(CC) -pthread -o $@ $^

$(LIBP2F): FORCE
	$(MAKE) -C p2f-lib build/host/libp2f.a

$(OUT)/third_party/%.o: third_party/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -w -c -o $@ $<

$(OUT)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c -o $@ $<

.PHONY: all FORCE
FORCE:
