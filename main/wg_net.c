#include "wg_net.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include "esp_timer.h"
#include <strings.h>
#include "lwip/inet.h"
#include "lwip/netdb.h"
#include "netbird_lite.h"
#include "lwip/netif.h"
#include "lwip/sockets.h"
#include "lwip/tcpip.h"

struct wg_info {
    struct ifreq device; // ifr_name stays empty without a NetBird interface
    uint32_t ip, mask;   // host byte order
};

// Runs in the tcpip thread: the netif fields may only be read there.
static void find_wireguard(void *arg)
{
    struct wg_info *w = arg;
    struct netif *iface;
    NETIF_FOREACH(iface) {
        if (iface->name[0] == 'w' && iface->name[1] == 'g' && netif_is_up(iface)) {
            netif_index_to_name(netif_get_index(iface), w->device.ifr_name);
            w->ip = lwip_ntohl(ip4_addr_get_u32(netif_ip4_addr(iface)));
            w->mask = lwip_ntohl(ip4_addr_get_u32(netif_ip4_netmask(iface)));
            return;
        }
    }
}

static bool wg_lookup(struct wg_info *w)
{
    *w = (struct wg_info){0};
    return tcpip_callback_wait(find_wireguard, w) == ERR_OK;
}

// IPv4 of a NetBird peer by its name: "homebox" or the full "homebox.netbird.example".
static bool peer_by_name(const char *host, struct in_addr *out)
{
    nbl_peer_info_t peers[8];
    int n = nbl_get_peers(peers, 8);
    size_t len = strlen(host);
    for (int i = 0; i < n; ++i) {
        const char *name = peers[i].name;
        size_t shortlen = strcspn(name, ".");
        if (shortlen && ((strlen(name) == len && !strcasecmp(name, host)) ||
                         (shortlen == len && !strncasecmp(name, host, len))))
            return inet_pton(AF_INET, peers[i].ip, out) == 1;
    }
    return false;
}

// "host[:port]": an IPv4 address, a NetBird peer name or a name that the Wi-Fi network's DNS knows.
// Returns NULL, or an error. A DNS lookup cannot be interrupted and may take several seconds.
static const char *resolve_endpoint(const char *endpoint, uint16_t default_port, struct sockaddr_in *addr)
{
    char host[64];
    size_t len = strcspn(endpoint, ":");
    if (!len || len >= sizeof(host) || strspn(endpoint, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-") < len)
        return "Invalid host:port";
    memcpy(host, endpoint, len);
    host[len] = 0;
    *addr = (struct sockaddr_in){.sin_family = AF_INET, .sin_port = htons(default_port)};
    if (endpoint[len]) {
        const char *port = endpoint + len + 1;
        size_t digits = strspn(port, "0123456789");
        if (!digits || digits > 5 || port[digits]) return "Invalid host:port";
        unsigned long value = strtoul(port, NULL, 10);
        if (!value || value > 65535) return "Invalid host:port";
        addr->sin_port = htons(value);
    }
    if (inet_pton(AF_INET, host, &addr->sin_addr) == 1 || peer_by_name(host, &addr->sin_addr)) return NULL;
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM}, *ai = NULL;
    if (getaddrinfo(host, NULL, &hints, &ai) || !ai) return "Unknown host";
    addr->sin_addr = ((struct sockaddr_in *)ai->ai_addr)->sin_addr;
    freeaddrinfo(ai);
    return NULL;
}

static int wait_fd(int fd, bool writing, int timeout_ms)
{
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(fd, &fds);
    struct timeval tv = {.tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000};
    return select(fd + 1, writing ? NULL : &fds, writing ? &fds : NULL, NULL, &tv);
}

bool wg_endpoint_path(const char *endpoint, net_path_t *path)
{
    struct sockaddr_in addr;
    struct wg_info w;
    if (resolve_endpoint(endpoint, 0, &addr) || !wg_lookup(&w)) return false;
    *path = net_classify(lwip_ntohl(addr.sin_addr.s_addr), w.ip, w.mask);
    return true;
}

// wait_fd() that asks cancel() every 50 ms; -2 when it said so.
static int wait_fd_cancel(int fd, bool writing, int timeout_ms, net_cancel_fn cancel)
{
    if (!cancel) return wait_fd(fd, writing, timeout_ms);
    for (int left = timeout_ms;; left -= 50) {
        if (cancel()) return -2;
        int rc = wait_fd(fd, writing, left < 50 ? left : 50);
        if (rc != 0 || left <= 50) return rc;
    }
}

const char *wg_tcp_connect(const char *endpoint, uint16_t default_port, int *fd_out, net_path_t *path_out,
                           net_cancel_fn cancel)
{
    struct sockaddr_in addr;
    const char *bad = resolve_endpoint(endpoint, default_port, &addr);
    if (bad) return bad;
    struct wg_info w;
    if (!wg_lookup(&w)) return "Tunnel unavailable";
    net_path_t path = net_classify(lwip_ntohl(addr.sin_addr.s_addr), w.ip, w.mask);
    if (path == NET_PATH_BLOCKED) return "Tunnel unavailable"; // never over Wi-Fi: no socket, no SYN
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return "No TCP socket";
    int flags = fcntl(fd, F_GETFL, 0), nodelay = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    // NetBird hosts are bound to the tunnel; other hosts follow the default route (Wi-Fi).
    if ((path != NET_PATH_TUNNEL || setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, &w.device, sizeof(w.device)) == 0) &&
        flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0) {
        int rc = connect(fd, (const struct sockaddr *)&addr, sizeof(addr));
        if (rc < 0 && errno == EINPROGRESS) {
            int waited = wait_fd_cancel(fd, true, 15000, cancel);
            if (waited == -2) {
                close(fd);
                return WG_CANCELLED;
            }
            if (waited > 0) {
                int err = 0;
                socklen_t size = sizeof(err);
                rc = getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &size);
                if (err) rc = -1;
            }
        }
        if (rc == 0) {
            *fd_out = fd;
            if (path_out) *path_out = path;
            return NULL;
        }
    }
    close(fd);
    return "TCP connect failed";
}

int wg_recv(int fd, void *data, size_t size, int timeout_ms, net_cancel_fn cancel)
{
    int rc = wait_fd_cancel(fd, false, timeout_ms, cancel);
    if (rc == -2) return WG_RECV_CANCELLED;
    if (rc == 0) return 0;
    if (rc < 0) return errno == EINTR ? 0 : -1;
    int n = recv(fd, data, size, 0);
    if (n < 0 && (errno == EWOULDBLOCK || errno == EINTR)) return 0;
    return n > 0 ? n : -1;
}

bool wg_send(int fd, const void *data, size_t size)
{
    const uint8_t *p = data;
    int64_t deadline = esp_timer_get_time() + 10000000;
    while (size) {
        if (esp_timer_get_time() > deadline) return false;
        int n = send(fd, p, size, 0);
        if (n > 0) {
            p += n;
            size -= n;
        } else if (n < 0 && (errno == EWOULDBLOCK || errno == EINTR)) {
            wait_fd(fd, true, 100);
        } else {
            return false;
        }
    }
    return true;
}
