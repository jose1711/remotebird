#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// TCP connections through the NetBird WireGuard interface (shared by VNC and SSH).

// Connects to "a.b.c.d[:port]"; returns NULL and a non-blocking socket in *fd, or an error.
const char *wg_tcp_connect(const char *endpoint, uint16_t default_port, int *fd);
// >0 bytes, 0 timeout, <0 closed or failed.
int wg_recv(int fd, void *data, size_t size, int timeout_ms);
bool wg_send(int fd, const void *data, size_t size);
