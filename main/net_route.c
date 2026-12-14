#include "net_route.h"
#include <stdbool.h>

net_path_t net_classify(uint32_t dst, uint32_t wg_ip, uint32_t wg_mask)
{
    if (wg_ip && wg_mask && (dst & wg_mask) == (wg_ip & wg_mask)) return NET_PATH_TUNNEL;
    if ((dst & 0xffc00000u) == 0x64400000u) return NET_PATH_BLOCKED; // 100.64.0.0/10, NetBird's range
    return NET_PATH_DIRECT;
}
