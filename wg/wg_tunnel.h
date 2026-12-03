/*
 * A WireGuard tunnel inside the app: WireGuard (wireguard-lwip) in front
 * of a userspace TCP/IP stack (lwIP), carried over a system UDP socket.
 * The PS4 lets homebrew open sockets but not create a VPN interface, so
 * the app's own connections go into the tunnel through p2f-lib's p2f_net
 * hook. Addresses outside the peer's AllowedIPs keep using the normal
 * network.
 */
#ifndef WG_TUNNEL_H
#define WG_TUNNEL_H

#include <stddef.h>
#include "p2f.h"

/* Read a wg-quick style config (one [Peer]) and bring the tunnel up. The
 * handshake runs in the background. Return 0, or -1 with the reason in
 * err. Call once. */
int wg_tunnel_start(const char *conf_path, char *err, size_t errlen);

/* The hooks for p2f_client_set_net(), or NULL if the tunnel is not running. */
const p2f_net *wg_tunnel_net(void);

/* A one-line status for the screen. Returns 1 while a session with the
 * peer is up, 0 while it is connecting, -1 when the tunnel is off. */
int wg_tunnel_status(char *out, size_t n);

#endif
