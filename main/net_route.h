#pragma once
#include <stdint.h>

typedef enum {
    NET_PATH_TUNNEL,  // inside the NetBird subnet: through the WireGuard interface
    NET_PATH_DIRECT,  // anything else: over Wi-Fi
    NET_PATH_BLOCKED, // NetBird/CGNAT address that the tunnel does not serve: must never go to Wi-Fi
} net_path_t;

// Decides where a TCP connection to dst goes. Addresses and the mask are in host byte order;
// wg_ip == 0 means that the NetBird interface does not exist (yet).
net_path_t net_classify(uint32_t dst, uint32_t wg_ip, uint32_t wg_mask);
