// Minimal single-page PDF writer for the eSCL shim.
//
// The scanner hands us either a JPEG stream (color) or packed/8-bit rows
// (mono/gray).  Both map straight onto a PDF image XObject, so no image
// encoder is needed -- which is why the shim can be built against libc alone.
//
// Copyright 2026 the KonicMinolta1590MF contributors
// GPL-2.0-or-later

#ifndef ESCL_PDF_H
#define ESCL_PDF_H

#include <stddef.h>
#include <stdint.h>

#include "km_net.h"

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
} sbuf;

int sb_put(sbuf *s, const void *p, size_t n);
int sb_printf(sbuf *s, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
void sb_free(sbuf *s);

/* Render pages as one PDF, in order.  Returns 0 on success. */
int pdf_from_pages(const km_page *const *pages, int n, sbuf *out);

/* Render one page as a PDF.  Returns 0 on success. */
int pdf_from_page(const km_page *pg, sbuf *out);

#endif /* ESCL_PDF_H */
