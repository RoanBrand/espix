/*
 * DNS for those who use this node as their exit node: a Tailscale client sends it every question then, over HTTP
 * (RFC 8484, by POST), at the address and port its peers know as the node's "peerapi".
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "platform.h"

#define DOH_CALLERS 8               /* at once, the others wait at the door: the board has 40 sockets in all */
#define DOH_POLL    (2 + DOH_CALLERS)

/* Listens at a port of this address, which is returned; 0 with errno. `may` says who may ask. */
uint16_t doh_open(const uint8_t ip4[4], bool (*may)(const uint8_t ip4[4]));

/* As the client's own: what to wait for, and what to do after. */
int  doh_poll(tsnet_poll_t p[DOH_POLL], int *wait_ms);
void doh_step(const tsnet_poll_t *p, int n);
