// Hardware-independent protocol helpers for the Konica Minolta pagepro 1590MF
// series scanner. See km1590mf_proto.h.
//
// Copyright 2026 the KonicMinolta1590MF contributors
// GPL-2.0-or-later

#include "km1590mf_proto.h"

#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

void km_buf_init(km_buf *b) {
    memset(b, 0, sizeof(*b));
}

void km_buf_free(km_buf *b) {
    free(b->data);
    memset(b, 0, sizeof(*b));
}

int km_buf_append(km_buf *b, const uint8_t *src, size_t n) {
    if (n == 0) {
        return 0;
    }

    /* Compact when the live bytes no longer fit in the tail. */
    if (b->start + b->len + n > b->cap) {
        if (b->len + n > b->cap) {
            size_t cap = b->cap ? b->cap : 4096;
            while (cap < b->len + n) {
                cap *= 2;
            }
            uint8_t *p = realloc(b->data, cap);
            if (!p) {
                return -1;
            }
            b->data = p;
            b->cap = cap;
        }
        if (b->start != 0) {
            memmove(b->data, b->data + b->start, b->len);
            b->start = 0;
        }
    }

    memcpy(b->data + b->start + b->len, src, n);
    b->len += n;
    return 0;
}

void km_buf_consume(km_buf *b, size_t n) {
    if (n >= b->len) {
        b->start = 0;
        b->len = 0;
    } else {
        b->start += n;
        b->len -= n;
    }
}

int km_parse_record(km_buf *b, const uint8_t **payload, size_t *payload_len,
                    size_t *record_len, uint8_t *rec_type) {
    if (b->len < 1) {
        return KM_REC_NEED_MORE;
    }

    const uint8_t *p = km_buf_head(b);
    uint8_t type = p[0];

    if (type == 0x80) {
        km_buf_consume(b, 1);
        return KM_REC_END_PAGE;
    }
    if (type == 0xC2) {
        km_buf_consume(b, 1);
        return KM_REC_NO_DOC;
    }
    if (type == 0x81 || type == 0x82) {
        /* Both markers end a page.  0x82 is what the ADF sends at the end of
         * every fed page and is followed by a small descriptor record
         * [len:2 LE][len bytes] (observed: 03 00 <page:2 LE> 84).  Consume it
         * so the next page's records stay aligned. */
        if (b->len < 3) {
            /* Bare marker: the descriptor record did not travel with it. */
            km_buf_consume(b, 1);
            return type == 0x81 ? KM_REC_NEXT_PAGE : KM_REC_END_PAGE;
        }
        size_t wl = (size_t)p[1] | ((size_t)p[2] << 8);
        if (wl >= 1 && wl <= 64) {
            if (b->len < 3 + wl) {
                return KM_REC_NEED_MORE;
            }
            km_buf_consume(b, 3 + wl);
        } else {
            /* Implausible length: treat the marker as a bare status byte. */
            km_buf_consume(b, 1);
        }
        return type == 0x81 ? KM_REC_NEXT_PAGE : KM_REC_END_PAGE;
    }
    if (type >= 0x80) {
        /* Other status bytes: 0x84/0x85 (duplex sync) are two bytes, the
         * rest are single-byte markers we simply skip. */
        if (type == 0x84 || type == 0x85) {
            if (b->len < 2) {
                return KM_REC_NEED_MORE;
            }
            km_buf_consume(b, 2);
        } else {
            km_buf_consume(b, 1);
        }
        return KM_REC_SKIP;
    }

    /* Data record: header < 0x80. */
    if (b->len < 3) {
        return KM_REC_NEED_MORE;
    }
    size_t wrapper_len = (size_t)p[1] | ((size_t)p[2] << 8);
    /* Guard against a garbled stream turning into a huge allocation/wait. */
    if (wrapper_len > 4096) {
        return KM_REC_ERROR;
    }
    size_t payload_hdr = 3 + wrapper_len;
    if (b->len < payload_hdr + 2) {
        return KM_REC_NEED_MORE;
    }
    size_t plen = (size_t)p[payload_hdr] | ((size_t)p[payload_hdr + 1] << 8);
    size_t total = payload_hdr + 2 + plen;
    if (b->len < total) {
        return KM_REC_NEED_MORE;
    }

    *payload = p + payload_hdr + 2;
    *payload_len = plen;
    *record_len = total;
    if (rec_type) {
        *rec_type = type;
    }
    return KM_REC_DATA;
}

size_t km_packbits_decode(const uint8_t *in, size_t in_len,
                          uint8_t *out, size_t out_len) {
    size_t i = 0;
    size_t o = 0;

    while (i < in_len && o < out_len) {
        int n = (int)(int8_t)in[i++];
        if (n >= 0) {
            size_t count = (size_t)n + 1;
            if (count > in_len - i) {
                count = in_len - i;
            }
            if (count > out_len - o) {
                count = out_len - o;
            }
            memcpy(out + o, in + i, count);
            i += count;
            o += count;
        } else if (n != -128) {
            /* 129..255 -> repeat next byte (257 - n) times. */
            size_t count = (size_t)(257 - (n & 0xFF));
            if (i >= in_len) {
                break;
            }
            uint8_t v = in[i++];
            if (count > out_len - o) {
                count = out_len - o;
            }
            memset(out + o, v, count);
            o += count;
        }
        /* n == -128 is a no-op. */
    }
    return o;
}

size_t km_bytes_per_line(km_mode mode, unsigned pixels) {
    if (mode == KM_MODE_LINEART) {
        return (pixels + 7u) / 8u;
    }
    if (mode == KM_MODE_COLOR) {
        return (size_t)pixels * 3u;
    }
    return pixels;
}

static int append_str(uint8_t *out, size_t cap, size_t *pos, const char *s) {
    size_t n = strlen(s);
    if (*pos + n > cap) {
        return -1;
    }
    memcpy(out + *pos, s, n);
    *pos += n;
    return 0;
}

static int append_fmt(uint8_t *out, size_t cap, size_t *pos, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));

static int append_fmt(uint8_t *out, size_t cap, size_t *pos, const char *fmt, ...) {
    char tmp[64];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof(tmp)) {
        return -1;
    }
    if (*pos + (size_t)n > cap) {
        return -1;
    }
    memcpy(out + *pos, tmp, (size_t)n);
    *pos += (size_t)n;
    return 0;
}

size_t km_build_scan_command(const km_scan_params *p, uint8_t *out, size_t cap) {
    size_t pos = 0;

    if (append_str(out, cap, &pos, "\x1bX\n") < 0 ||
        append_fmt(out, cap, &pos, "R=%d,%d\n", p->resolution, p->resolution) < 0) {
        return 0;
    }

    switch (p->mode) {
    case KM_MODE_LINEART:
        if (append_str(out, cap, &pos, "M=TEXT\nC=RLENGTH\n") < 0) {
            return 0;
        }
        break;
    case KM_MODE_GRAY:
        if (append_str(out, cap, &pos, "M=GRAY256\nC=RLENGTH\n") < 0) {
            return 0;
        }
        break;
    case KM_MODE_COLOR:
        if (append_str(out, cap, &pos, "M=CGRAY\nC=JPEG\n") < 0) {
            return 0;
        }
        break;
    default:
        return 0;
    }

    if (p->brightness == 0) {
        if (append_str(out, cap, &pos, "B=0\n") < 0) {
            return 0;
        }
    } else if (append_fmt(out, cap, &pos, "B=%+d\n", p->brightness) < 0) {
        return 0;
    }

    if (p->contrast == 0) {
        if (append_str(out, cap, &pos, "N=0\n") < 0) {
            return 0;
        }
    } else if (append_fmt(out, cap, &pos, "N=%+d\n", p->contrast) < 0) {
        return 0;
    }

    if (append_str(out, cap, &pos, "U=OFF\nP=OFF\n") < 0 ||
        append_fmt(out, cap, &pos, "A=%d,%d,%d,%d\n",
                   p->left, p->top, p->right, p->bottom) < 0) {
        return 0;
    }

    /* D= selects simplex/duplex output, not the paper source; the source is
     * chosen by a separate \x1bS command.  We only support simplex scans. */
    if (append_str(out, cap, &pos, "D=SIN\n") < 0) {
        return 0;
    }

    if (pos + 1 > cap) {
        return 0;
    }
    out[pos++] = 0x80;
    return pos;
}

size_t km_build_source_command(km_source source, uint8_t *out, size_t cap) {
    const char *body = (source == KM_SOURCE_ADF) ? "\x1b" "S\nADF\n"
                                                 : "\x1b" "S\nFB\n";
    size_t n = strlen(body);
    if (n + 1 > cap) {
        return 0;
    }
    memcpy(out, body, n);
    out[n] = 0x80;
    return n + 1;
}

size_t km_build_next_page_command(uint8_t *out, size_t cap) {
    static const uint8_t cmd[] = { 0x1b, 'X', '\n', 0x80 };
    if (cap < sizeof(cmd)) {
        return 0;
    }
    memcpy(out, cmd, sizeof(cmd));
    return sizeof(cmd);
}
