#include "wg_net.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include "esp_timer.h"
#include "lwip/inet.h"
#include "lwip/netif.h"
#include "lwip/sockets.h"
#include "lwip/tcpip.h"

static void find_wireguard(void *arg)
{
    struct ifreq *device = arg;
    struct netif *iface;
    NETIF_FOREACH(iface) {
        if (iface->name[0] == 'w' && iface->name[1] == 'g' && netif_is_up(iface)) {
            netif_index_to_name(netif_get_index(iface), device->ifr_name);
            return;
        }
    }
}

static bool parse_endpoint(const char *endpoint, uint16_t default_port, struct sockaddr_in *addr)
{
    char ip[16];
    size_t len = strcspn(endpoint, ":");
    if (!len || len >= sizeof(ip)) return false;
    memcpy(ip, endpoint, len);
    ip[len] = 0;
    *addr = (struct sockaddr_in){.sin_family = AF_INET, .sin_port = htons(default_port)};
    if (inet_pton(AF_INET, ip, &addr->sin_addr) != 1) return false;
    if (endpoint[len]) {
        const char *port = endpoint + len + 1;
        size_t digits = strspn(port, "0123456789");
        if (!digits || digits > 5 || port[digits]) return false;
        unsigned long value = strtoul(port, NULL, 10);
        if (!value || value > 65535) return false;
        addr->sin_port = htons(value);
    }
    return true;
}

static int wait_fd(int fd, bool writing, int timeout_ms)
{
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(fd, &fds);
    struct timeval tv = {.tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000};
    return select(fd + 1, writing ? NULL : &fds, writing ? &fds : NULL, NULL, &tv);
}

const char *wg_tcp_connect(const char *endpoint, uint16_t default_port, int *fd_out)
{
    struct sockaddr_in addr;
    if (!parse_endpoint(endpoint, default_port, &addr)) return "Invalid IP:port";
    struct ifreq device = {0};
    if (tcpip_callback_wait(find_wireguard, &device) != ERR_OK || !device.ifr_name[0]) return "Tunnel unavailable";
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return "No TCP socket";
    int flags = fcntl(fd, F_GETFL, 0), nodelay = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, &device, sizeof(device)) == 0 && flags >= 0 &&
        fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0) {
        int rc = connect(fd, (const struct sockaddr *)&addr, sizeof(addr));
        if (rc < 0 && errno == EINPROGRESS && wait_fd(fd, true, 15000) > 0) {
            int err = 0;
            socklen_t size = sizeof(err);
            rc = getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &size);
            if (err) rc = -1;
        }
        if (rc == 0) {
            *fd_out = fd;
            return NULL;
        }
    }
    close(fd);
    return "TCP connect failed";
}

int wg_recv(int fd, void *data, size_t size, int timeout_ms)
{
    int rc = wait_fd(fd, false, timeout_ms);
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
