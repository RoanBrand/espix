/* What tun.c and tailscaled.c share. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define TUN_NAME "tailscale0"

/* As root: the interface, up at this tailnet address. 0, or -1 with errno. */
int tun_open(const uint8_t ip4[4]);

/* The control server gives this node another address than tun_open() was told, or its first. */
void tun_new_address(const uint8_t ip4[4]);

/* What it is a way to for others: networks, comma-separated ("192.168.1.0/24"), and the internet. 0, or -1 for a bad one. */
int tun_offer(const char *routes, bool internet);

/* TCP to this port of the node's own address is let in from any peer, whatever the filter says of it: who listens there asks... */
void tun_let_in(uint16_t port);

/* ...whether the tailnet's rules let this peer use the internet through this node. */
bool tun_may_internet(const uint8_t ip4[4]);

