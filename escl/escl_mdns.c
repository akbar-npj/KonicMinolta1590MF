// Tiny mDNS/DNS-SD responder for the eSCL shim.  See escl_mdns.h.
//
// Scope: one service instance, one host name, one IPv4 address.  Records are
// announced and answered without name compression; that is slightly larger on
// the wire but always valid, and it keeps the encoder small enough to audit.
//
// Copyright 2026 the KonicMinolta1590MF contributors
// GPL-2.0-or-later

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "escl_mdns.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#define MDNS_ADDR    "224.0.0.251"
#define MDNS_PORT    5353
#define MDNS_TTL     4500
#define MDNS_TTL_HST 120
#define PKT_MAX      1500

#define T_A    1
#define T_PTR  12
#define T_TXT  16
#define T_SRV  33
#define T_ANY  255

#define C_IN        1
#define C_IN_FLUSH  0x8001

static char g_instance[128];   /* "KONICA MINOLTA pagepro 1590MF" */
static char g_service[192];    /* "<instance>._uscan._tcp.local" */
static char g_host[128];       /* "km1590mf.local" */
static char g_enum[64];        /* "_services._dns-sd._udp.local" */
static char g_uuid[40];
static uint16_t g_port;
static uint32_t g_addr;
static int g_goodbye;          /* emit records with TTL 0 */

/* ---- wire helpers ----------------------------------------------------- */

static size_t dn_name(uint8_t *p, const char *name) {
    size_t o = 0;
    const char *s = name;

    while (*s) {
        const char *dot = strchr(s, '.');
        size_t n = dot ? (size_t)(dot - s) : strlen(s);
        if (n == 0 || n > 63) {
            break;
        }
        p[o++] = (uint8_t)n;
        memcpy(p + o, s, n);
        o += n;
        s += n;
        if (*s == '.') {
            s++;
        }
    }
    p[o++] = 0;
    return o;
}

static size_t put16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFF);
    return 2;
}

static size_t put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v & 0xFF);
    return 4;
}

/* Append the owner name plus RR type/class/ttl, then reserve the RDLENGTH
 * field.  Returns the offset of the RDATA (just past RDLENGTH) and stores the
 * RDLENGTH offset in *lenoff so rr_fix() can patch it.  Returns 0 on overflow. */
static size_t rr_head(uint8_t *p, size_t cap, size_t off, const char *owner,
                      uint16_t type, uint16_t cls, uint32_t ttl,
                      size_t *lenoff) {
    if (off + 300 > cap) {
        return 0;
    }
    /* A goodbye is the same record with TTL 0 and no cache-flush bit, so
     * clients drop it instead of caching it for another 75 minutes. */
    if (g_goodbye) {
        ttl = 0;
        cls &= 0x7fff;
    }
    off += dn_name(p + off, owner);
    off += put16(p + off, type);
    off += put16(p + off, cls);
    off += put32(p + off, ttl);

    *lenoff = off;
    return off + put16(p + off, 0);
}

static void rr_fix(uint8_t *p, size_t lenoff, size_t end) {
    put16(p + lenoff, (uint16_t)(end - lenoff - 2));
}

/* ---- record emitters -------------------------------------------------- */

static size_t emit_ptr(uint8_t *p, size_t cap, size_t off, const char *owner,
                       const char *target) {
    size_t l;

    off = rr_head(p, cap, off, owner, T_PTR, C_IN, MDNS_TTL, &l);
    if (off == 0) {
        return 0;
    }
    off += dn_name(p + off, target);
    rr_fix(p, l, off);
    return off;
}

static size_t emit_srv(uint8_t *p, size_t cap, size_t off) {
    size_t l;

    off = rr_head(p, cap, off, g_service, T_SRV, C_IN_FLUSH, MDNS_TTL_HST, &l);
    if (off == 0) {
        return 0;
    }
    off += put16(p + off, 0);      /* priority */
    off += put16(p + off, 0);      /* weight */
    off += put16(p + off, g_port); /* port */
    off += dn_name(p + off, g_host);
    rr_fix(p, l, off);
    return off;
}

static size_t emit_a(uint8_t *p, size_t cap, size_t off) {
    size_t l;

    off = rr_head(p, cap, off, g_host, T_A, C_IN_FLUSH, MDNS_TTL_HST, &l);
    if (off == 0) {
        return 0;
    }
    p[off++] = (uint8_t)(g_addr >> 24);
    p[off++] = (uint8_t)(g_addr >> 16);
    p[off++] = (uint8_t)(g_addr >> 8);
    p[off++] = (uint8_t)(g_addr & 0xFF);
    rr_fix(p, l, off);
    return off;
}

static size_t emit_txt(uint8_t *p, size_t cap, size_t off) {
    char keys[16][256];
    char adminurl[192];
    int nkeys = 0;
    size_t l;

    /* Real eSCL devices publish uuid, adminurl and representation; some
     * clients key off them even though the spec marks them optional.  Give
     * adminurl as a literal address: Android apps that follow it cannot
     * resolve a .local name through the system resolver. */
    snprintf(adminurl, sizeof(adminurl), "adminurl=http://%u.%u.%u.%u:%u/",
             (g_addr >> 24) & 0xFF, (g_addr >> 16) & 0xFF,
             (g_addr >> 8) & 0xFF, g_addr & 0xFF, (unsigned)g_port);

    snprintf(keys[nkeys++], sizeof(keys[0]), "txtvers=1");
    snprintf(keys[nkeys++], sizeof(keys[0]), "vers=2.0");
    snprintf(keys[nkeys++], sizeof(keys[0]), "rs=eSCL");
    snprintf(keys[nkeys++], sizeof(keys[0]), "ty=KONICA MINOLTA pagepro 1590MF");
    snprintf(keys[nkeys++], sizeof(keys[0]), "mdl=pagepro 1590MF");
    snprintf(keys[nkeys++], sizeof(keys[0]), "mfg=KONICA MINOLTA");
    snprintf(keys[nkeys++], sizeof(keys[0]),
             "pdl=application/pdf,image/jpeg");
    snprintf(keys[nkeys++], sizeof(keys[0]), "cs=color,grayscale,binary");
    snprintf(keys[nkeys++], sizeof(keys[0]), "is=platen,adf");
    snprintf(keys[nkeys++], sizeof(keys[0]), "duplex=F");
    snprintf(keys[nkeys++], sizeof(keys[0]), "uuid=%s", g_uuid);
    snprintf(keys[nkeys++], sizeof(keys[0]), "%s", adminurl);
    snprintf(keys[nkeys++], sizeof(keys[0]),
             "representation=/eSCL/ScannerCapabilities");
    snprintf(keys[nkeys++], sizeof(keys[0]), "note=Open Source eSCL shim");

    off = rr_head(p, cap, off, g_service, T_TXT, C_IN_FLUSH, MDNS_TTL, &l);
    if (off == 0) {
        return 0;
    }

    for (int i = 0; i < nkeys; i++) {
        size_t n = strlen(keys[i]);
        if (n > 255 || off + 1 + n > cap) {
            return 0;
        }
        p[off++] = (uint8_t)n;
        memcpy(p + off, keys[i], n);
        off += n;
    }
    rr_fix(p, l, off);
    return off;
}

/* ---- packet assembly -------------------------------------------------- */

enum {
    SET_PTR    = 1u << 0,
    SET_SRV    = 1u << 1,
    SET_TXT    = 1u << 2,
    SET_A      = 1u << 3,
    SET_ENUM   = 1u << 4
};

/* Emit one record set into whichever section the caller is filling. */
static size_t emit_set(uint8_t *p, size_t cap, size_t off, unsigned set,
                       uint16_t *count) {
    *count = 0;

    if (set & SET_ENUM) {
        off = emit_ptr(p, cap, off, g_enum, "_uscan._tcp.local");
        if (off == 0) {
            return 0;
        }
        (*count)++;
    }
    if (set & SET_PTR) {
        off = emit_ptr(p, cap, off, "_uscan._tcp.local", g_service);
        if (off == 0) {
            return 0;
        }
        (*count)++;
    }
    if (set & SET_SRV) {
        off = emit_srv(p, cap, off);
        if (off == 0) {
            return 0;
        }
        (*count)++;
    }
    if (set & SET_TXT) {
        off = emit_txt(p, cap, off);
        if (off == 0) {
            return 0;
        }
        (*count)++;
    }
    if (set & SET_A) {
        off = emit_a(p, cap, off);
        if (off == 0) {
            return 0;
        }
        (*count)++;
    }
    return off;
}

/* A DNS response has separate answer and additional sections, and clients are
 * entitled to discard answer records that do not correspond to the question.
 * SRV/TXT/A therefore have to travel in the additional section, or the client
 * sees the PTR and can never resolve the instance. */
static size_t build(uint8_t *p, size_t cap, unsigned aset, unsigned addset) {
    size_t off = 12;
    uint16_t ancount = 0;
    uint16_t arcount = 0;

    off = emit_set(p, cap, off, aset, &ancount);
    if (off == 0) {
        return 0;
    }
    off = emit_set(p, cap, off, addset, &arcount);
    if (off == 0) {
        return 0;
    }

    p[0] = 0;
    p[1] = 0;
    put16(p + 2, 0x8400);      /* response, authoritative */
    put16(p + 4, 0);           /* qdcount */
    put16(p + 6, ancount);
    put16(p + 8, 0);           /* nscount */
    put16(p + 10, arcount);
    return off;
}

/* `unicast` is non-NULL when the querier set the QU bit and asked for a direct
 * reply; otherwise the answer is multicast to the group. */
static void send_packet(int fd, unsigned aset, unsigned addset,
                        const struct sockaddr_in *unicast) {
    uint8_t pkt[PKT_MAX];
    size_t n = build(pkt, sizeof(pkt), aset, addset);
    struct sockaddr_in dst;

    if (n == 0) {
        return;
    }

    if (unicast) {
        dst = *unicast;
    } else {
        memset(&dst, 0, sizeof(dst));
        dst.sin_family = AF_INET;
        dst.sin_port = htons(MDNS_PORT);
        dst.sin_addr.s_addr = inet_addr(MDNS_ADDR);
    }
    (void)sendto(fd, pkt, n, 0, (struct sockaddr *)&dst, sizeof(dst));
}

/* ---- query parsing ---------------------------------------------------- */

/* Skip a possibly-compressed name; returns the offset just past it, or 0. */
static size_t skip_name(const uint8_t *p, size_t len, size_t off) {
    while (off < len) {
        uint8_t n = p[off];
        if (n == 0) {
            return off + 1;
        }
        if ((n & 0xC0) == 0xC0) {
            return off + 2 <= len ? off + 2 : 0;
        }
        off += 1u + n;
    }
    return 0;
}

/* Decode a name into a dotted, lower-cased string.  Returns 0 on failure. */
static int read_name(const uint8_t *p, size_t len, size_t off, char *out,
                     size_t outcap) {
    size_t o = 0;

    while (off < len) {
        uint8_t n = p[off];
        if (n == 0) {
            if (o > 0) {
                out[o - 1] = '\0';
            } else {
                out[0] = '\0';
            }
            return 1;
        }
        if ((n & 0xC0) == 0xC0) {
            /* Compression pointer: queries do not normally use these, but
             * accept and stop here. */
            return o > 0;
        }
        if (n > 63 || off + 1 + n > len) {
            return 0;
        }
        if (o + n + 1 >= outcap) {
            return 0;
        }
        for (size_t i = 0; i < n; i++) {
            out[o++] = (char)tolower(p[off + 1 + i]);
        }
        out[o++] = '.';
        off += 1u + n;
    }
    return 0;
}

void mdns_poll(int fd) {
    uint8_t pkt[PKT_MAX];
    struct sockaddr_in from;
    socklen_t flen = sizeof(from);
    ssize_t n;

    for (;;) {
        n = recvfrom(fd, pkt, sizeof(pkt), MSG_DONTWAIT,
                     (struct sockaddr *)&from, &flen);
        if (n <= 0) {
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                return;
            }
            if (n < 0 && errno == EINTR) {
                continue;
            }
            return;
        }
        if (n < 12) {
            continue;
        }
        if (pkt[2] & 0x80) {
            continue; /* a response, not a query */
        }

        int qd = (pkt[4] << 8) | pkt[5];
        size_t off = 12;

        for (int i = 0; i < qd && off < (size_t)n; i++) {
            char qname[256];
            uint16_t qtype;

            if (!read_name(pkt, (size_t)n, off, qname, sizeof(qname))) {
                break;
            }
            off = skip_name(pkt, (size_t)n, off);
            if (off == 0 || off + 4 > (size_t)n) {
                break;
            }
            qtype = (uint16_t)((pkt[off] << 8) | pkt[off + 1]);
            /* Top bit of the class field is the "unicast response requested"
             * bit.  mDNSResponder sets it for one-shot lookups. */
            int want_unicast = (pkt[off + 2] & 0x80) != 0;
            off += 4; /* qtype + qclass */

            unsigned aset = 0;
            unsigned addset = 0;

            if (strcasecmp(qname, g_enum) == 0) {
                aset = SET_ENUM;
                addset = SET_PTR | SET_SRV | SET_TXT | SET_A;
            } else if (strcasecmp(qname, "_uscan._tcp.local") == 0) {
                if (qtype == T_ANY) {
                    aset = SET_PTR | SET_SRV | SET_TXT | SET_A;
                } else if (qtype == T_PTR) {
                    aset = SET_PTR;
                    addset = SET_SRV | SET_TXT | SET_A;
                } else if (qtype == T_SRV) {
                    aset = SET_SRV;
                    addset = SET_A;
                } else if (qtype == T_TXT) {
                    aset = SET_TXT;
                    addset = SET_A;
                } else if (qtype == T_A) {
                    aset = SET_A;
                }
            } else if (strcasecmp(qname, g_service) == 0) {
                if (qtype == T_ANY) {
                    aset = SET_SRV | SET_TXT | SET_A;
                } else if (qtype == T_SRV) {
                    aset = SET_SRV;
                    addset = SET_A;
                } else if (qtype == T_TXT) {
                    aset = SET_TXT;
                    addset = SET_A;
                } else if (qtype == T_A) {
                    aset = SET_A;
                }
            } else if (strcasecmp(qname, g_host) == 0) {
                aset = SET_A;
            } else {
                continue;
            }

            if (aset || addset) {
                if (want_unicast) {
                    send_packet(fd, aset, addset, &from);
                }
                /* Always multicast as well.  The QU bit is only a hint, and a
                 * client that sets it while listening solely on the group
                 * socket would otherwise never see the answer. */
                send_packet(fd, aset, addset, NULL);
            }
        }
    }
}

void mdns_announce(int fd) {
    send_packet(fd, SET_PTR | SET_SRV | SET_TXT | SET_A, 0, NULL);
}

/* Withdraw the service: same records, TTL 0.  Sent on shutdown so a stopped
 * shim does not linger in client caches. */
void mdns_bye(int fd) {
    g_goodbye = 1;
    send_packet(fd, SET_PTR | SET_SRV | SET_TXT | SET_A, 0, NULL);
    g_goodbye = 0;
}

/* ---- setup ------------------------------------------------------------ */

int mdns_start(const char *instance, const char *host, uint16_t port,
               uint32_t addr, const char *uuid) {
    int fd;
    int one = 1;
    struct sockaddr_in sa;
    struct ip_mreq mreq;

    snprintf(g_instance, sizeof(g_instance), "%s", instance);
    snprintf(g_service, sizeof(g_service), "%s._uscan._tcp.local", instance);
    snprintf(g_host, sizeof(g_host), "%s", host);
    snprintf(g_enum, sizeof(g_enum), "_services._dns-sd._udp.local");
    snprintf(g_uuid, sizeof(g_uuid), "%s", uuid ? uuid : "");
    g_port = port;
    g_addr = addr;

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return -1;
    }

    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#ifdef SO_REUSEPORT
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
#endif

    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(MDNS_PORT);
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        close(fd);
        return -1;
    }

    memset(&mreq, 0, sizeof(mreq));
    mreq.imr_multiaddr.s_addr = inet_addr(MDNS_ADDR);
    mreq.imr_interface.s_addr = htonl(addr);
    if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0) {
        close(fd);
        return -1;
    }
    setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &one, sizeof(one));

    /* Pin outgoing announcements to the same interface the service address
     * belongs to; otherwise they leave via the default route and are never
     * seen by clients on the printer's network. */
    {
        struct in_addr iface;
        iface.s_addr = htonl(addr);
        if (setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &iface,
                       sizeof(iface)) < 0) {
            close(fd);
            return -1;
        }
    }

    return fd;
}

void mdns_stop(int fd) {
    if (fd >= 0) {
        close(fd);
    }
}
