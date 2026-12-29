/* tun.h and server.h name lwIP's input function; with /dev/net/tun there is none. */
#pragma once
typedef void *netif_input_fn;
