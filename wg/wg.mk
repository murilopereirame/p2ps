# The WireGuard tunnel sources (lwIP + wireguard-lwip + wg/), shared by the
# PS4 Makefile and the desktop test (tests/wg/Makefile). Paths are relative
# to the repository root.
LWIP_SRC_DIR := third_party/lwip/src
WGL_SRC_DIR  := third_party/wireguard-lwip/src

WG_SRC := $(wildcard $(LWIP_SRC_DIR)/core/*.c) \
          $(wildcard $(LWIP_SRC_DIR)/core/ipv4/*.c) \
          $(wildcard $(LWIP_SRC_DIR)/api/*.c) \
          $(WGL_SRC_DIR)/wireguard.c $(WGL_SRC_DIR)/crypto.c \
          $(wildcard $(WGL_SRC_DIR)/crypto/refc/*.c) \
          wg/wireguardif.c wg/wg_platform.c wg/wg_os.c wg/wg_conf.c \
          wg/wg_tunnel.c wg/lwip/sys_arch.c

# wg/ first: its wireguard-platform.h and wireguardif.h win.
WG_INC := -Iwg -Iwg/lwip -I$(LWIP_SRC_DIR)/include -I$(WGL_SRC_DIR)
