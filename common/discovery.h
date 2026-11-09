/*
 * discovery.h — UDP scheduler discovery (Section 2C).
 *
 * Request  (broadcast):  "OSN_DISCOVER_V1"
 * Reply    (unicast)  :  "OSN_SCHEDULER_V1 <tcp_port>"
 * The scheduler's IP is taken from the reply's source address.
 *
 * The probe is sent to 255.255.255.255, to every interface's own
 * broadcast address (getifaddrs) and to 127.0.0.1 (same-machine runs).
 * Some networks block broadcast; that is what the fallback address is for.
 */
#ifndef OSN_DISCOVERY_H
#define OSN_DISCOVERY_H

#include <stdint.h>
#include <stddef.h>

/* Scheduler side. Returns a bound UDP fd (SO_REUSEADDR/SO_REUSEPORT) or -1. */
int discovery_responder_open(uint16_t udp_port);
/* Call when the UDP fd is readable. Returns 1 if it replied to a valid
 * request (peer is filled with "ip:port" for logging), 0 otherwise. */
int discovery_responder_handle(int fd, uint16_t tcp_port, char *peer, size_t peersz);

/* Worker/client side: up to DISCOVERY_RETRIES attempts, each waiting up to
 * DISCOVERY_TIMEOUT_MS. Returns 0 and fills ip/port on success, -1 if
 * nobody answered (then use the command-line fallback). */
int discovery_find(uint16_t udp_port, char *ip_out, size_t ipsz, uint16_t *port_out);

#endif /* OSN_DISCOVERY_H */
