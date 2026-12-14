#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "net_route.h"

// TCP connections (shared by VNC and SSH): NetBird addresses go through the WireGuard interface,
// other addresses directly over Wi-Fi.

// Polled while waiting: true when the user wants to stop (see keyboard_cancel_pressed). May be NULL.
typedef bool (*net_cancel_fn)(void);
#define WG_CANCELLED "Cancelled"     // returned by wg_tcp_connect when cancel() said so
#define WG_RECV_CANCELLED (-2)       // returned by wg_recv

// Connects to "host[:port]": an IPv4 address, a NetBird peer name or a DNS name; returns NULL and a non-blocking socket in *fd, or an error.
// *path (optional) tells which way the connection goes. A NetBird (100.64.0.0/10) address that the
// tunnel does not serve fails with "Tunnel unavailable" and never touches Wi-Fi.
const char *wg_tcp_connect(const char *endpoint, uint16_t default_port, int *fd, net_path_t *path,
                           net_cancel_fn cancel);
// Which way a connection to the endpoint would go; false when the endpoint is not valid.
bool wg_endpoint_path(const char *endpoint, net_path_t *path);
// >0 bytes, 0 timeout, <0 closed or failed, WG_RECV_CANCELLED when cancel() said so.
int wg_recv(int fd, void *data, size_t size, int timeout_ms, net_cancel_fn cancel);
bool wg_send(int fd, const void *data, size_t size);
