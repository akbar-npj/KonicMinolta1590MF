// Minimal single-page PDF writer for the eSCL shim.  See escl_pdf.h.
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

#define PDF_OBJ_COUNT 5

int pdf_from_page(const km_page *pg, sbuf *out) {
    long offs[PDF_OBJ_COUNT + 1];
    double wpt, hpt;
    const char *colorspace;
    int bpc;

    memset(out, 0, sizeof(*out));
    memset(offs, 0, sizeof(offs));

    if (!pg || !pg->data || pg->len == 0 || pg->width == 0 || pg->height == 0) {
        return -1;
    }
    if (pg->dpi == 0) {
        return -1;
    }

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

    /* Header.  The binary comment keeps transfer tools from mangling it. */
    if (sb_put(out, "%PDF-1.4\n%\xE2\xE3\xCF\xD3\n", 15) < 0) {
        goto fail;
    }

    /* 1: catalog */
    offs[1] = (long)out->len;
    if (sb_printf(out, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n") < 0) {
        goto fail;
    }

    /* 2: page tree */
    offs[2] = (long)out->len;
    if (sb_printf(out,
                  "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n") < 0) {
        goto fail;
    }

    /* 3: page */
    offs[3] = (long)out->len;
    if (sb_printf(out,
                  "3 0 obj\n<< /Type /Page /Parent 2 0 R "
                  "/MediaBox [0 0 %.2f %.2f] "
                  "/Resources << /XObject << /Im0 5 0 R >> "
                  "/ProcSet [/PDF /ImageB /ImageC /ImageI] >> "
                  "/Contents 4 0 R >>\nendobj\n",
                  wpt, hpt) < 0) {
        goto fail;
    }

    /* 4: content stream */
    {
        char content[160];
        int clen = snprintf(content, sizeof(content),
                            "q\n%.2f 0 0 %.2f 0 0 cm\n/Im0 Do\nQ\n", wpt, hpt);

        if (clen < 0) {
            goto fail;
        }
        offs[4] = (long)out->len;
        if (sb_printf(out, "4 0 obj\n<< /Length %d >>\nstream\n", clen) < 0) {
            goto fail;
        }
        if (sb_put(out, content, (size_t)clen) < 0 ||
            sb_put(out, "endstream\nendobj\n", 17) < 0) {
            goto fail;
        }
    }

    /* 5: image XObject */
    offs[5] = (long)out->len;
    if (sb_printf(out,
                  "5 0 obj\n<< /Type /XObject /Subtype /Image "
                  "/Width %u /Height %u /ColorSpace %s /BitsPerComponent %d ",
                  pg->width, pg->height, colorspace, bpc) < 0) {
        goto fail;
    }

    if (pg->is_jpeg) {
        if (sb_printf(out, "/Filter /DCTDecode ") < 0) {
            goto fail;
        }
    } else if (bpc == 1) {
        /* The scanner emits 1 = black; PDF DeviceGray uses 0 = black. */
        if (sb_printf(out, "/Decode [1 0] ") < 0) {
            goto fail;
        }
    }

    if (sb_printf(out, "/Length %zu >>\nstream\n", pg->len) < 0) {
        goto fail;
    }
    if (sb_put(out, pg->data, pg->len) < 0) {
        goto fail;
    }
    if (sb_put(out, "\nendstream\nendobj\n", 18) < 0) {
        goto fail;
    }

    /* Cross-reference table. */
    {
        long xref = (long)out->len;

        if (sb_printf(out, "xref\n0 %d\n", PDF_OBJ_COUNT + 1) < 0) {
            goto fail;
        }
        if (sb_put(out, "0000000000 65535 f \n", 20) < 0) {
            goto fail;
        }
        for (int i = 1; i <= PDF_OBJ_COUNT; i++) {
            if (sb_printf(out, "%010ld 00000 n \n", offs[i]) < 0) {
                goto fail;
            }
        }
        if (sb_printf(out,
                      "trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%ld\n%%%%EOF\n",
                      PDF_OBJ_COUNT + 1, xref) < 0) {
            goto fail;
        }
    }
    return 0;

fail:
    sb_free(out);
    return -1;
}
