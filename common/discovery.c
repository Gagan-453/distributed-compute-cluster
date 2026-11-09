/* discovery.c — see discovery.h */
#include "discovery.h"
#include "net.h"
#include "protocol.h"
#include "util.h"

#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

int discovery_responder_open(uint16_t udp_port)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#ifdef SO_REUSEPORT
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
#endif
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons(udp_port);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    set_nonblocking(fd);
    return fd;
}

int discovery_responder_handle(int fd, uint16_t tcp_port, char *peer, size_t peersz)
{
    char buf[256];
    struct sockaddr_in from;
    socklen_t fl = sizeof from;
    ssize_t n = recvfrom(fd, buf, sizeof buf - 1, 0, (struct sockaddr *)&from, &fl);
    if (n <= 0)
        return 0;
    buf[n] = '\0';
    if (strcmp(buf, DISCOVERY_REQUEST) != 0)
        return 0; /* someone else's traffic on this port: ignore */

    char reply[64];
    int len = snprintf(reply, sizeof reply, "%s %u", DISCOVERY_REPLY, tcp_port);
    sendto(fd, reply, (size_t)len, 0, (struct sockaddr *)&from, fl);
    if (peer)
        sockaddr_to_str(&from, peer, peersz);
    return 1;
}

static void send_probe_to(int fd, struct in_addr addr, uint16_t port)
{
    struct sockaddr_in to;
    memset(&to, 0, sizeof to);
    to.sin_family = AF_INET;
    to.sin_addr = addr;
    to.sin_port = htons(port);
    /* Errors are expected on some interfaces; ignore them. */
    (void)sendto(fd, DISCOVERY_REQUEST, strlen(DISCOVERY_REQUEST), 0,
                 (struct sockaddr *)&to, sizeof to);
}

static void send_probes(int fd, uint16_t port)
{
    struct in_addr a;
    a.s_addr = htonl(INADDR_BROADCAST);
    send_probe_to(fd, a, port);
    a.s_addr = htonl(INADDR_LOOPBACK);
    send_probe_to(fd, a, port);

    struct ifaddrs *ifs = NULL;
    if (getifaddrs(&ifs) != 0)
        return;
    for (struct ifaddrs *i = ifs; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET)
            continue;
        if (!(i->ifa_flags & IFF_UP) || !(i->ifa_flags & IFF_BROADCAST))
            continue;
        if (!i->ifa_broadaddr)
            continue;
        send_probe_to(fd, ((struct sockaddr_in *)i->ifa_broadaddr)->sin_addr, port);
    }
    freeifaddrs(ifs);
}

int discovery_find(uint16_t udp_port, char *ip_out, size_t ipsz, uint16_t *port_out)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);

    for (int attempt = 0; attempt < DISCOVERY_RETRIES; attempt++) {
        send_probes(fd, udp_port);
        int64_t deadline = now_ms() + DISCOVERY_TIMEOUT_MS;
        for (;;) {
            int left = (int)(deadline - now_ms());
            if (left <= 0)
                break;
            struct pollfd p = {fd, POLLIN, 0};
            int pr = poll(&p, 1, left);
            if (pr < 0 && errno == EINTR)
                continue;
            if (pr <= 0)
                break;

            char buf[128];
            struct sockaddr_in from;
            socklen_t fl = sizeof from;
            ssize_t n = recvfrom(fd, buf, sizeof buf - 1, 0, (struct sockaddr *)&from, &fl);
            if (n <= 0)
                continue;
            buf[n] = '\0';
            unsigned port = 0;
            char tag[32];
            if (sscanf(buf, "%31s %u", tag, &port) != 2 ||
                strcmp(tag, DISCOVERY_REPLY) != 0 || port == 0 || port > 65535)
                continue;
            inet_ntop(AF_INET, &from.sin_addr, ip_out, (socklen_t)ipsz);
            *port_out = (uint16_t)port;
            close(fd);
            return 0;
        }
    }
    close(fd);
    return -1;
}
