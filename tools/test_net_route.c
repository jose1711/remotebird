// Host test of the tunnel/direct decision:
//   gcc -fsanitize=address,undefined -I main -o /path/to/t tools/test_net_route.c main/net_route.c && /path/to/t
#include "net_route.h"
#include <stdio.h>

#define IP(a, b, c, d) ((uint32_t)(a) << 24 | (b) << 16 | (c) << 8 | (d))
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

int main(void)
{
    int fails = 0;
    uint32_t wg = IP(100, 84, 12, 5), mask16 = 0xffff0000u;
    CHECK(net_classify(IP(100, 84, 200, 1), wg, mask16) == NET_PATH_TUNNEL);   // NetBird peer
    CHECK(net_classify(IP(100, 85, 0, 1), wg, mask16) == NET_PATH_BLOCKED);    // CGNAT outside the subnet
    CHECK(net_classify(IP(100, 64, 0, 1), 0, 0) == NET_PATH_BLOCKED);          // no tunnel yet
    CHECK(net_classify(IP(100, 127, 255, 255), 0, 0) == NET_PATH_BLOCKED);     // last CGNAT address
    CHECK(net_classify(IP(100, 63, 255, 255), 0, 0) == NET_PATH_DIRECT);       // just below the range
    CHECK(net_classify(IP(100, 128, 0, 0), wg, mask16) == NET_PATH_DIRECT);    // just above the range
    CHECK(net_classify(IP(192, 168, 1, 10), wg, mask16) == NET_PATH_DIRECT);   // LAN host
    CHECK(net_classify(IP(192, 168, 1, 10), 0, 0) == NET_PATH_DIRECT);         // LAN host, no tunnel
    CHECK(net_classify(IP(10, 0, 0, 1), IP(10, 0, 0, 2), 0xffffff00u) == NET_PATH_TUNNEL); // custom NetBird range
    CHECK(net_classify(IP(10, 0, 1, 1), IP(10, 0, 0, 2), 0xffffff00u) == NET_PATH_DIRECT);
    CHECK(net_classify(IP(8, 8, 8, 8), wg, 0) == NET_PATH_DIRECT);             // mask 0 is not "everything"
    printf("fails=%d\n", fails);
    return fails;
}
