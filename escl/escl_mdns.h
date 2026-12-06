// Tiny mDNS/DNS-SD responder that advertises an eSCL scanner as
// _uscan._tcp.local.  No Avahi, no D-Bus: just a UDP socket on 5353.
//
// macOS and iOS only discover scanners through Bonjour, so this is what makes
// the shim show up in Image Capture at all.
//
// Copyright 2026 the KonicMinolta1590MF contributors
// GPL-2.0-or-later

#ifndef ESCL_MDNS_H
#define ESCL_MDNS_H

#include <stdint.h>

/* Start the responder.  `instance` is the human-readable service name,
 * `host` the DNS name to publish (e.g. "km1590mf.local"), `port` the HTTP
 * port the shim listens on, `addr` the IPv4 address to publish in host byte
 * order and `uuid` the same UUID the eSCL capabilities report.  Returns the
 * socket fd, or -1. */
int mdns_start(const char *instance, const char *host, uint16_t port,
               uint32_t addr, const char *uuid);

/* Handle pending queries.  Non-blocking. */
void mdns_poll(int fd);

/* Send an unsolicited announcement (call at startup and periodically). */
void mdns_announce(int fd);

/* Withdraw the service (records with TTL 0).  Call before stopping. */
void mdns_bye(int fd);

void mdns_stop(int fd);

#endif /* ESCL_MDNS_H */
