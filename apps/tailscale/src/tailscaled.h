/* What tun.c and tailscaled.c share. */
#pragma once

#include <stdint.h>

/* As root: the interface, up at this tailnet address. 0, or -1 with errno. */
int tun_open(const uint8_t ip4[4]);

/* The control server gives this node another address than tun_open() was told, or its first. */
void tun_new_address(const uint8_t ip4[4]);
