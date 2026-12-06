// Network transport and page collector for the eSCL shim.  See km_net.h.
//
// Copyright 2026 the KonicMinolta1590MF contributors
// GPL-2.0-or-later

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "km_net.h"

#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define NET_GREETING      "+OK 200\r\n"
#define NET_GREETING_LEN  9
#define CMD_TIMEOUT_MS    5000
#define READ_TIMEOUT_MS   2000
#define PAGE_TIMEOUT_MS   90000

/* net_recv: >0 bytes read, 0 timeout, -1 error. */
static int net_recv(kmnet *n, uint8_t *buf, size_t len, int timeout_ms) {
    struct pollfd pfd;
    int pr;

    pfd.fd = n->fd;
    pfd.events = POLLIN;
    pfd.revents = 0;

    do {
        pr = poll(&pfd, 1, timeout_ms);
    } while (pr < 0 && errno == EINTR);

    if (pr == 0) {
        return 0;
    }
    if (pr < 0) {
        return -1;
    }

    for (;;) {
        ssize_t r = recv(n->fd, buf, len, 0);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return 0;
            }
            return -1;
        }
        if (r == 0) {
            return -1; /* peer closed */
        }
        return (int)r;
    }
}

static int net_send_all(kmnet *n, const uint8_t *buf, size_t len) {
    size_t sent = 0;

    while (sent < len) {
        struct pollfd pfd;
        int pr;

        pfd.fd = n->fd;
        pfd.events = POLLOUT;
        pfd.revents = 0;

        do {
            pr = poll(&pfd, 1, CMD_TIMEOUT_MS);
        } while (pr < 0 && errno == EINTR);

        if (pr <= 0) {
            return -1;
        }

        ssize_t w = send(n->fd, buf + sent, len - sent, MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        sent += (size_t)w;
    }
    return 0;
}

/* Pull at least one byte into the receive buffer. */
static int fill(kmnet *n, int timeout_ms) {
    uint8_t tmp[8192];
    int r = net_recv(n, tmp, sizeof(tmp), timeout_ms);

    if (r <= 0) {
        return r;
    }
    if (km_buf_append(&n->rx, tmp, (size_t)r) < 0) {
        return -1;
    }
    return 1;
}

/* The device acknowledges a source-select command with a single status byte. */
static void wait_ack(kmnet *n, int timeout_ms) {
    int waited = 0;

    while (waited < timeout_ms) {
        if (n->rx.len > 0) {
            km_buf_consume(&n->rx, 1);
            return;
        }
        if (fill(n, 500) <= 0) {
            waited += 500;
        }
    }
}

int kmnet_open(kmnet *n, const char *host, int port) {
    struct addrinfo hints;
    struct addrinfo *res = NULL;
    char portstr[16];
    int fd = -1;

    memset(n, 0, sizeof(*n));
    n->fd = -1;
    n->port = port;
    km_buf_init(&n->rx);
    snprintf(n->host, sizeof(n->host), "%s", host);

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(portstr, sizeof(portstr), "%d", port);

    if (getaddrinfo(host, portstr, &hints, &res) != 0) {
        return -1;
    }

    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            continue;
        }
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) {
            break;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);

    if (fd < 0) {
        km_buf_free(&n->rx);
        return -1;
    }
    n->fd = fd;

    /* The service greets with "+OK 200\r\n" before accepting commands. */
    int got = 0;
    int waited = 0;
    char greet[NET_GREETING_LEN];

    while (got < NET_GREETING_LEN && waited < 5000) {
        int r = net_recv(n, (uint8_t *)greet + got,
                         (size_t)(NET_GREETING_LEN - got), 500);
        if (r == 0) {
            waited += 500;
            continue;
        }
        if (r < 0) {
            break;
        }
        got += r;
    }

    if (got != NET_GREETING_LEN ||
        memcmp(greet, NET_GREETING, NET_GREETING_LEN) != 0) {
        close(fd);
        n->fd = -1;
        km_buf_free(&n->rx);
        return -1;
    }
    return 0;
}

void kmnet_close(kmnet *n) {
    if (n->fd >= 0) {
        close(n->fd);
        n->fd = -1;
    }
    km_buf_free(&n->rx);
}

int kmnet_begin(kmnet *n, const km_scan_params *p, int page_no) {
    uint8_t cmd[256];
    size_t len;

    if (page_no <= 1) {
        len = km_build_source_command(p->source, cmd, sizeof(cmd));
        if (len == 0) {
            return -1;
        }
        if (net_send_all(n, cmd, len) < 0) {
            return -1;
        }
        wait_ack(n, 3000);

        len = km_build_scan_command(p, cmd, sizeof(cmd));
    } else {
        len = km_build_next_page_command(cmd, sizeof(cmd));
    }

    if (len == 0) {
        return -1;
    }
    return net_send_all(n, cmd, len);
}

/* ---- page accumulation ------------------------------------------------ */

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
} acc;

static int acc_put(acc *a, const void *src, size_t n) {
    if (a->len + n > a->cap) {
        size_t cap = a->cap ? a->cap : 65536;
        while (cap < a->len + n) {
            cap *= 2;
        }
        uint8_t *p = realloc(a->data, cap);
        if (!p) {
            return -1;
        }
        a->data = p;
        a->cap = cap;
    }
    if (n) {
        memcpy(a->data + a->len, src, n);
    }
    a->len += n;
    return 0;
}

/* Minimal SOF scan: returns the frame's pixel dimensions. */
static int jpeg_dims(const uint8_t *d, size_t n, unsigned *w, unsigned *h) {
    size_t i;

    if (n < 4 || d[0] != 0xFF || d[1] != 0xD8) {
        return -1;
    }
    i = 2;
    while (i + 3 < n) {
        uint8_t m;

        if (d[i] != 0xFF) {
            i++;
            continue;
        }
        m = d[i + 1];
        if (m == 0xFF) {
            i++;
            continue;
        }
        if (m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7)) {
            i += 2;
            continue;
        }
        if (m == 0xD9) {
            return -1;
        }
        size_t seglen = ((size_t)d[i + 2] << 8) | d[i + 3];
        if (seglen < 2) {
            return -1;
        }
        if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
            if (i + 9 > n) {
                return -1;
            }
            *h = ((unsigned)d[i + 5] << 8) | d[i + 6];
            *w = ((unsigned)d[i + 7] << 8) | d[i + 8];
            return 0;
        }
        i += 2 + seglen;
    }
    return -1;
}

int kmnet_read_page(kmnet *n, const km_scan_params *p, km_page *out) {
    unsigned px = (unsigned)(p->right - p->left);
    size_t bpl = km_bytes_per_line(p->mode, px);
    acc rows;
    acc jpeg;
    unsigned rowcount = 0;
    int waited = 0;
    int idle = 0;
    int status = -1;

    memset(out, 0, sizeof(*out));
    memset(&rows, 0, sizeof(rows));
    memset(&jpeg, 0, sizeof(jpeg));

    if (px == 0 || bpl == 0) {
        return -1;
    }

    for (;;) {
        const uint8_t *payload = NULL;
        size_t plen = 0, rlen = 0;
        uint8_t rtype = 0;
        int r = km_parse_record(&n->rx, &payload, &plen, &rlen, &rtype);

        if (r == KM_REC_DATA) {
            if (p->mode == KM_MODE_COLOR) {
                if (acc_put(&jpeg, payload, plen) < 0) {
                    goto oom;
                }
            } else {
                if ((rtype & 0x03) == 0x02) {
                    uint8_t *row = malloc(bpl);
                    if (!row) {
                        goto oom;
                    }
                    size_t got = km_packbits_decode(payload, plen, row, bpl);
                    if (got < bpl) {
                        memset(row + got, 0, bpl - got);
                    }
                    int rc = acc_put(&rows, row, bpl);
                    free(row);
                    if (rc < 0) {
                        goto oom;
                    }
                } else {
                    uint8_t *row = calloc(1, bpl);
                    if (!row) {
                        goto oom;
                    }
                    memcpy(row, payload, plen < bpl ? plen : bpl);
                    int rc = acc_put(&rows, row, bpl);
                    free(row);
                    if (rc < 0) {
                        goto oom;
                    }
                }
                rowcount++;
            }
            km_buf_consume(&n->rx, rlen);
            continue;
        }

        if (r == KM_REC_END_PAGE || r == KM_REC_NEXT_PAGE) {
            status = 1;
            break;
        }

        if (r == KM_REC_NO_DOC) {
            status = (rowcount == 0 && jpeg.len == 0) ? 0 : 1;
            break;
        }

        if (r == KM_REC_SKIP) {
            continue;
        }

        if (r == KM_REC_ERROR) {
            status = -1;
            break;
        }

        /* KM_REC_NEED_MORE */
        {
            int f = fill(n, READ_TIMEOUT_MS);
            if (f < 0) {
                status = -1;
                break;
            }
            if (f == 0) {
                waited += READ_TIMEOUT_MS;

                /* Silence is normal while the lamp and motor spin up (about
                 * five seconds), so a timeout alone never ends the page.  A
                 * page that stops mid-stream without a status byte is closed
                 * only after six seconds of quiet, which matches the
                 * behaviour the SANE backend has on this hardware. */
                if (n->rx.len == 0 && (rowcount > 0 || jpeg.len > 0)) {
                    if (++idle >= 3) {
                        status = 1;
                        break;
                    }
                } else {
                    idle = 0;
                }

                if (waited > PAGE_TIMEOUT_MS) {
                    status = (rowcount > 0 || jpeg.len > 0) ? 1 : 0;
                    break;
                }
            }
        }
    }

    if (status <= 0) {
        free(rows.data);
        free(jpeg.data);
        return status;
    }

    out->mode = p->mode;
    out->dpi = (unsigned)p->resolution;
    out->width = px;

    if (p->mode == KM_MODE_COLOR) {
        unsigned jw = 0, jh = 0;
        if (jpeg_dims(jpeg.data, jpeg.len, &jw, &jh) == 0) {
            out->width = jw;
            out->height = jh;
        } else {
            /* Fall back to the requested geometry. */
            out->height = (unsigned)(p->bottom - p->top);
        }
        out->data = jpeg.data;
        out->len = jpeg.len;
        out->is_jpeg = 1;
        free(rows.data);
        return jpeg.len ? 1 : 0;
    }

    out->height = rowcount;
    out->data = rows.data;
    out->len = rows.len;
    out->is_jpeg = 0;
    free(jpeg.data);
    return rowcount ? 1 : 0;

oom:
    free(rows.data);
    free(jpeg.data);
    return -1;
}

void km_page_free(km_page *pg) {
    if (!pg) {
        return;
    }
    free(pg->data);
    memset(pg, 0, sizeof(*pg));
}
