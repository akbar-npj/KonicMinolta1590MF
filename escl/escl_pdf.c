// Minimal PDF writer for the eSCL shim.  See escl_pdf.h.
//
// Pages are emitted as they arrive, so a batch can be streamed to the client
// instead of leaving it silent for the whole scan.  That forces the object
// order: page objects first, then the page tree, then the catalog.  PDF allows
// any order -- the trailer points at the catalog -- and every object number
// stays contiguous, so the xref can be written at the end.
//
// Copyright 2026 the KonicMinolta1590MF contributors
// GPL-2.0-or-later

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "escl_pdf.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESCL_HAVE_ZLIB
#include <zlib.h>
#endif

int sb_put(sbuf *s, const void *p, size_t n) {
    if (s->len + n > s->cap) {
        size_t cap = s->cap ? s->cap : 65536;
        while (cap < s->len + n) {
            cap *= 2;
        }
        uint8_t *q = realloc(s->data, cap);
        if (!q) {
            return -1;
        }
        s->data = q;
        s->cap = cap;
    }
    if (n) {
        memcpy(s->data + s->len, p, n);
    }
    s->len += n;
    return 0;
}

int sb_printf(sbuf *s, const char *fmt, ...) {
    char tmp[512];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);

    if (n < 0) {
        return -1;
    }
    if ((size_t)n >= sizeof(tmp)) {
        /* Grow into a heap buffer for the rare long line. */
        char *big = malloc((size_t)n + 1);
        if (!big) {
            return -1;
        }
        va_start(ap, fmt);
        vsnprintf(big, (size_t)n + 1, fmt, ap);
        va_end(ap);
        int rc = sb_put(s, big, (size_t)n);
        free(big);
        return rc;
    }
    return sb_put(s, tmp, (size_t)n);
}

void sb_free(sbuf *s) {
    if (!s) {
        return;
    }
    free(s->data);
    memset(s, 0, sizeof(*s));
}

/* ------------------------------------------------------------------ */

struct pdfw {
    pdf_sink sink;
    void *ctx;
    long pos;          /* bytes already handed to the sink */
    sbuf buf;          /* bytes not yet flushed */
    long *offs;        /* object offsets, indexed by object number */
    int off_cap;
    int npages;
    int failed;
};

static int w_flush(pdfw *w) {
    if (w->failed) {
        return -1;
    }
    if (w->buf.len == 0) {
        return 0;
    }
    if (w->sink(w->ctx, w->buf.data, w->buf.len) < 0) {
        w->failed = 1;
        return -1;
    }
    w->pos += (long)w->buf.len;
    w->buf.len = 0;
    return 0;
}

static long w_tell(const pdfw *w) {
    return w->pos + (long)w->buf.len;
}

static int w_put(pdfw *w, const void *p, size_t n) {
    if (w->failed) {
        return -1;
    }
    if (sb_put(&w->buf, p, n) < 0) {
        w->failed = 1;
        return -1;
    }
    return 0;
}

static int w_printf(pdfw *w, const char *fmt, ...) {
    char tmp[512];
    va_list ap;
    int n;

    if (w->failed) {
        return -1;
    }
    va_start(ap, fmt);
    n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof(tmp)) {
        w->failed = 1;
        return -1;
    }
    return w_put(w, tmp, (size_t)n);
}

static int w_setoff(pdfw *w, long obj, long off) {
    if (obj >= w->off_cap) {
        int cap = w->off_cap ? w->off_cap : 64;
        long *p;

        while (cap <= obj) {
            cap *= 2;
        }
        p = realloc(w->offs, (size_t)cap * sizeof(*p));
        if (!p) {
            w->failed = 1;
            return -1;
        }
        memset(p + w->off_cap, 0, (size_t)(cap - w->off_cap) * sizeof(*p));
        w->offs = p;
        w->off_cap = cap;
    }
    w->offs[obj] = off;
    return 0;
}

/* Object layout: pages are 3+3i (page), 4+3i (content), 5+3i (image); the
 * page tree is 2 and the catalog 1, both written at close. */
static long obj_page(int i) { return 3 + 3L * i; }

pdfw *pdfw_open(pdf_sink sink, void *ctx) {
    pdfw *w = calloc(1, sizeof(*w));

    if (!w) {
        return NULL;
    }
    w->sink = sink;
    w->ctx = ctx;

    /* Header.  The binary comment keeps transfer tools from mangling it. */
    if (w_put(w, "%PDF-1.4\n%\xE2\xE3\xCF\xD3\n", 15) < 0) {
        pdfw_abort(w);
        return NULL;
    }
    return w;
}

/* Compression for 8-bit grayscale rows.
 *
 * Colour arrives as JPEG and 1-bit mono is one bit per pixel, so gray is the
 * only shape that reaches the PDF as raw bytes -- 8 MB for an A4 page.  With
 * zlib we emit a zlib stream and /FlateDecode; without it, RunLengthDecode,
 * which is nearly as good on text pages and needs no dependency. */
#ifdef ESCL_HAVE_ZLIB
static int flate_put(sbuf *s, const uint8_t *in, size_t n) {
    uLongf cap = compressBound((uLong)n);
    uint8_t *tmp = malloc(cap ? (size_t)cap : 1);
    int rc;

    if (!tmp) {
        return -1;
    }
    rc = compress2(tmp, &cap, in, (uLong)n, Z_DEFAULT_COMPRESSION);
    if (rc == Z_OK && sb_put(s, tmp, (size_t)cap) < 0) {
        rc = Z_MEM_ERROR;
    }
    free(tmp);
    return rc == Z_OK ? 0 : -1;
}
#else
/* PDF RunLengthDecode.
 *
 * A header byte 0..127 introduces that many + 1 literal bytes; 129..255
 * repeats the next byte 257 - header times; 128 ends the data.  Scanned
 * gray pages are mostly flat paper, so this removes most of the 8 MB a raw
 * A4 page costs without needing zlib. */
static int rle_put(sbuf *s, const uint8_t *in, size_t n) {
    size_t i = 0;

    while (i < n) {
        size_t run = 1;

        while (i + run < n && run < 128 && in[i + run] == in[i]) {
            run++;
        }
        /* A repeat costs two bytes, so a pair only ties with carrying it in a
         * literal and breaks the literal in two.  Require three. */
        if (run >= 3) {
            uint8_t hdr = (uint8_t)(257 - run);

            if (sb_put(s, &hdr, 1) < 0 || sb_put(s, in + i, 1) < 0) {
                return -1;
            }
            i += run;
            continue;
        }

        /* Literal run: stop before the next run a repeat can encode, and
         * never exceed the 128-byte limit. */
        {
            size_t start = i++;

            while (i < n && i - start < 128 &&
                   !(i + 2 < n && in[i] == in[i + 1] &&
                     in[i] == in[i + 2])) {
                i++;
            }
            uint8_t hdr = (uint8_t)(i - start - 1);

            if (sb_put(s, &hdr, 1) < 0 ||
                sb_put(s, in + start, i - start) < 0) {
                return -1;
            }
        }
    }

    {
        uint8_t eod = 128;

        return sb_put(s, &eod, 1);
    }
}
#endif

int pdfw_page(pdfw *w, const km_page *pg) {
    double wpt, hpt;
    const char *colorspace;
    int bpc;
    int i;
    long page_obj, content_obj, image_obj;
    sbuf comp = { 0 };
    const void *img;
    size_t img_len;
    const char *filter = NULL;

    if (!w || w->failed || !pg || !pg->data || pg->len == 0 ||
        pg->width == 0 || pg->height == 0 || pg->dpi == 0) {
        return -1;
    }

    i = w->npages;
    page_obj = obj_page(i);
    content_obj = page_obj + 1;
    image_obj = page_obj + 2;

    wpt = (double)pg->width * 72.0 / (double)pg->dpi;
    hpt = (double)pg->height * 72.0 / (double)pg->dpi;

    if (pg->is_jpeg) {
        colorspace = "/DeviceRGB";
        bpc = 8;
    } else if (pg->mode == KM_MODE_GRAY) {
        colorspace = "/DeviceGray";
        bpc = 8;
    } else {
        colorspace = "/DeviceGray";
        bpc = 1;
    }

    if (w_setoff(w, page_obj, w_tell(w)) < 0 ||
        w_printf(w,
                 "%ld 0 obj\n<< /Type /Page /Parent 2 0 R "
                 "/MediaBox [0 0 %.2f %.2f] "
                 "/Resources << /XObject << /Im0 %ld 0 R >> "
                 "/ProcSet [/PDF /ImageB /ImageC /ImageI] >> "
                 "/Contents %ld 0 R >>\nendobj\n",
                 page_obj, wpt, hpt, image_obj, content_obj) < 0) {
        return -1;
    }

    {
        char content[160];
        int clen = snprintf(content, sizeof(content),
                            "q\n%.2f 0 0 %.2f 0 0 cm\n/Im0 Do\nQ\n", wpt, hpt);

        if (clen < 0) {
            return -1;
        }
        if (w_setoff(w, content_obj, w_tell(w)) < 0 ||
            w_printf(w, "%ld 0 obj\n<< /Length %d >>\nstream\n",
                     content_obj, clen) < 0 ||
            w_put(w, content, (size_t)clen) < 0 ||
            w_put(w, "endstream\nendobj\n", 17) < 0) {
            return -1;
        }
    }

    /* 8-bit grayscale is the only shape that reaches the PDF as raw bytes.
     * Compress it, and keep the result only when it is actually smaller, so
     * an incompressible page never grows. */
    img = pg->data;
    img_len = pg->len;
    if (!pg->is_jpeg && bpc == 8) {
#ifdef ESCL_HAVE_ZLIB
        if (flate_put(&comp, pg->data, pg->len) < 0) {
            return -1;
        }
        if (comp.len < pg->len) {
            img = comp.data;
            img_len = comp.len;
            filter = "/Filter /FlateDecode ";
        }
#else
        if (rle_put(&comp, pg->data, pg->len) < 0) {
            return -1;
        }
        if (comp.len < pg->len) {
            img = comp.data;
            img_len = comp.len;
            filter = "/Filter /RunLengthDecode ";
        }
#endif
    }

    if (w_setoff(w, image_obj, w_tell(w)) < 0 ||
        w_printf(w,
                 "%ld 0 obj\n<< /Type /XObject /Subtype /Image "
                 "/Width %u /Height %u /ColorSpace %s /BitsPerComponent %d ",
                 image_obj, pg->width, pg->height, colorspace, bpc) < 0) {
        sb_free(&comp);
        return -1;
    }

    if (pg->is_jpeg) {
        if (w_printf(w, "/Filter /DCTDecode ") < 0) {
            sb_free(&comp);
            return -1;
        }
    } else if (bpc == 1) {
        /* The scanner emits 1 = black; PDF DeviceGray uses 0 = black. */
        if (w_printf(w, "/Decode [1 0] ") < 0) {
            sb_free(&comp);
            return -1;
        }
    } else if (filter) {
        if (w_printf(w, "%s", filter) < 0) {
            sb_free(&comp);
            return -1;
        }
    }

    if (w_printf(w, "/Length %zu >>\nstream\n", img_len) < 0 ||
        w_put(w, img, img_len) < 0 ||
        w_put(w, "\nendstream\nendobj\n", 18) < 0) {
        sb_free(&comp);
        return -1;
    }
    sb_free(&comp);

    w->npages++;
    /* Hand the page to the client now: the next one takes seconds to scan. */
    return w_flush(w);
}

int pdfw_close(pdfw *w) {
    long xref;
    int obj_count;

    if (!w || w->failed || w->npages == 0) {
        pdfw_abort(w);
        return -1;
    }

    obj_count = 2 + 3 * w->npages;

    /* Page tree. */
    if (w_setoff(w, 2, w_tell(w)) < 0 ||
        w_printf(w, "2 0 obj\n<< /Type /Pages /Kids [") < 0) {
        goto fail;
    }
    for (int i = 0; i < w->npages; i++) {
        if (w_printf(w, "%s%ld 0 R", i ? " " : "", obj_page(i)) < 0) {
            goto fail;
        }
    }
    if (w_printf(w, "] /Count %d >>\nendobj\n", w->npages) < 0) {
        goto fail;
    }

    /* Catalog last: it is only reachable through the trailer. */
    if (w_setoff(w, 1, w_tell(w)) < 0 ||
        w_printf(w, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n") < 0) {
        goto fail;
    }

    xref = w_tell(w);
    if (w_printf(w, "xref\n0 %d\n", obj_count + 1) < 0 ||
        w_put(w, "0000000000 65535 f \n", 20) < 0) {
        goto fail;
    }
    for (int i = 1; i <= obj_count; i++) {
        if (w_printf(w, "%010ld 00000 n \n", w->offs[i]) < 0) {
            goto fail;
        }
    }
    if (w_printf(w,
                 "trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%ld\n%%%%EOF\n",
                 obj_count + 1, xref) < 0) {
        goto fail;
    }
    if (w_flush(w) < 0) {
        goto fail;
    }

    free(w->offs);
    free(w->buf.data);
    free(w);
    return 0;

fail:
    pdfw_abort(w);
    return -1;
}

void pdfw_abort(pdfw *w) {
    if (!w) {
        return;
    }
    free(w->offs);
    sb_free(&w->buf);
    free(w);
}

long pdfw_bytes(const pdfw *w) {
    return w ? w->pos + (long)w->buf.len : 0;
}

/* ------------------------------------------------------------------ */

typedef struct {
    sbuf *out;
} mem_sink_ctx;

static int mem_sink(void *ctx, const void *p, size_t n) {
    mem_sink_ctx *m = ctx;

    return sb_put(m->out, p, n);
}

int pdf_from_pages(const km_page *const *pages, int n, sbuf *out) {
    mem_sink_ctx ctx;
    pdfw *w;

    memset(out, 0, sizeof(*out));

    if (!pages || n <= 0) {
        return -1;
    }

    ctx.out = out;
    w = pdfw_open(mem_sink, &ctx);
    if (!w) {
        sb_free(out);
        return -1;
    }
    for (int i = 0; i < n; i++) {
        if (pdfw_page(w, pages[i]) < 0) {
            pdfw_abort(w);
            sb_free(out);
            return -1;
        }
    }
    if (pdfw_close(w) < 0) {
        sb_free(out);
        return -1;
    }
    return 0;
}

int pdf_from_page(const km_page *pg, sbuf *out) {
    const km_page *one[1];

    one[0] = pg;
    return pdf_from_pages(one, 1, out);
}
