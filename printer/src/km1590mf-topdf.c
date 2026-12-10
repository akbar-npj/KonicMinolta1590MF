/*
 * km1590mf-topdf - CUPS filter: text/plain, image/jpeg, image/png -> PDF
 *
 * This file is part of the Konica Minolta pagepro 1590MF driver.
 *
 * Copyright 2026 the KonicMinolta1590MF contributors
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 * Why this exists: CUPS on the OpenWrt feed has no cups-filters, so
 * texttopdf, imagetoraster and psftoraster are all absent, and Ghostscript
 * cannot read JPEG or PNG.  The MIME rules in ../mime/ route text/plain,
 * image/jpeg and image/png here, and this filter turns them into a PDF that
 * pdftoraster can then rasterise for rastertokm1590mf.
 *
 * Layout follows the deployed binary: PDF 1.4, one Courier font object,
 * image XObjects with an explicit /ColorSpace and /Filter.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <png.h>
#include <zlib.h>

#define PROGNAME "km1590mf-topdf"

/* ------------------------------------------------------------------ */
/* growable buffer                                                     */
/* ------------------------------------------------------------------ */

typedef struct {
    unsigned char *p;
    size_t len;
    size_t cap;
} buf;

static void bput(buf *b, const void *data, size_t n)
{
    if (b->len + n > b->cap) {
        size_t cap = b->cap ? b->cap : 65536;
        while (cap < b->len + n)
            cap *= 2;
        unsigned char *np = realloc(b->p, cap);
        if (!np) {
            fprintf(stderr, "ERROR: " PROGNAME ": out of memory\n");
            exit(1);
        }
        b->p = np;
        b->cap = cap;
    }
    memcpy(b->p + b->len, data, n);
    b->len += n;
}

static void bputs(buf *b, const char *s)
{
    bput(b, s, strlen(s));
}

static void bprintf(buf *b, const char *fmt, ...)
{
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    if ((size_t)n < sizeof(tmp)) {
        bput(b, tmp, (size_t)n);
        return;
    }
    char *big = malloc((size_t)n + 1);
    if (!big)
        return;
    va_start(ap, fmt);
    vsnprintf(big, (size_t)n + 1, fmt, ap);
    va_end(ap);
    bput(b, big, (size_t)n);
    free(big);
}

/* ------------------------------------------------------------------ */
/* page geometry                                                       */
/* ------------------------------------------------------------------ */

struct page_size {
    const char *name;
    int w, h;                   /* points */
};

static const struct page_size page_sizes[] = {
    { "A4", 595, 842 },
    { "A5", 420, 595 },
    { "A6", 298, 420 },
    { "B5", 499, 709 },
    { "Letter", 612, 792 },
    { "Legal", 612, 1008 },
    { "Tabloid", 792, 1224 },
};

static struct page_size media = { "A4", 595, 842 };

static void pick_page_size(const char *options)
{
    const char *p = strstr(options, "PageSize=");
    size_t i;

    if (!p)
        return;

    p += 9;
    for (i = 0; i < sizeof(page_sizes) / sizeof(page_sizes[0]); i++) {
        size_t n = strlen(page_sizes[i].name);
        if (!strncmp(p, page_sizes[i].name, n) &&
            (p[n] == '\0' || p[n] == ' ' || p[n] == ',')) {
            media = page_sizes[i];
            return;
        }
    }
}

/* ------------------------------------------------------------------ */
/* input                                                               */
/* ------------------------------------------------------------------ */

static unsigned char *read_all(FILE *fp, size_t *out_len)
{
    buf b = { 0 };
    unsigned char chunk[65536];
    size_t n;

    while ((n = fread(chunk, 1, sizeof(chunk), fp)) > 0)
        bput(&b, chunk, n);

    if (ferror(fp)) {
        fprintf(stderr, "ERROR: " PROGNAME ": read error: %s\n", strerror(errno));
        exit(1);
    }

    *out_len = b.len;
    return b.p;
}

/* ------------------------------------------------------------------ */
/* PDF writer                                                          */
/* ------------------------------------------------------------------ */

#define MAX_OBJ 64

struct pdf {
    buf b;
    size_t offs[MAX_OBJ];
    int next;                   /* next object number to hand out */
};

static void stream_obj(struct pdf *d, int num, const char *dict,
                       const unsigned char *data, size_t len)
{
    d->offs[num] = d->b.len;
    if (dict && dict[0])
        bprintf(&d->b, "%d 0 obj\n<< %s /Length %lu >>\nstream\n",
                num, dict, (unsigned long)len);
    else
        bprintf(&d->b, "%d 0 obj\n<< /Length %lu >>\nstream\n",
                num, (unsigned long)len);
    bput(&d->b, data, len);
    bputs(&d->b, "\nendstream\nendobj\n");
}

static void pdf_header(struct pdf *d)
{
    memset(d, 0, sizeof(*d));
    d->next = 1;

    bputs(&d->b, "%PDF-1.4\n");
    bput(&d->b, "%\xe2\xe3\xcf\xd3\n", 6);
}

static void pdf_finish(struct pdf *d)
{
    int i;
    size_t xref = d->b.len;

    bprintf(&d->b, "xref\n0 %d\n", d->next);
    bputs(&d->b, "0000000000 65535 f \n");
    for (i = 1; i < d->next; i++)
        bprintf(&d->b, "%010lu 00000 n \n", (unsigned long)d->offs[i]);

    bprintf(&d->b,
            "trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%lu\n%%%%EOF\n",
            d->next, (unsigned long)xref);

    fwrite(d->b.p, 1, d->b.len, stdout);
    fflush(stdout);
}

/*
 * Objects 1..3 are always the catalog, the page tree and the font, so a page
 * can reference /F1 without a special case.  Page objects start at 4 and step
 * by two (page, then its content or image stream).
 */
static void write_preamble(struct pdf *d, int pages)
{
    int i;

    d->offs[1] = d->b.len;
    bputs(&d->b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");

    d->offs[2] = d->b.len;
    bprintf(&d->b, "2 0 obj\n<< /Type /Pages /Kids [");
    for (i = 0; i < pages; i++)
        bprintf(&d->b, " %d 0 R", 4 + 2 * i);
    bprintf(&d->b, " ] /Count %d >>\nendobj\n", pages);

    d->offs[3] = d->b.len;
    bputs(&d->b, "3 0 obj\n<< /Type /Font /Subtype /Type1 /BaseFont /Courier "
                 "/Encoding /WinAnsiEncoding >>\nendobj\n");

    d->next = 4;
}

static void page_obj(struct pdf *d, int num, int contents, int image)
{
    d->offs[num] = d->b.len;
    bprintf(&d->b, "%d 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 %d %d]\n"
                   " /Resources << /Font << /F1 3 0 R >>",
            num, media.w, media.h);
    if (image)
        bputs(&d->b, " /XObject << /Im0 5 0 R >>");
    bprintf(&d->b, " >> /Contents %d 0 R >>\nendobj\n", contents);
}

/* ------------------------------------------------------------------ */
/* image pages                                                         */
/* ------------------------------------------------------------------ */

static void write_image_pdf(struct pdf *d, const unsigned char *data, size_t len,
                            const char *colorspace, const char *filter,
                            const char *decode, int w, int h)
{
    /* Fit inside a 40 pt margin, preserving aspect ratio. */
    int maxw = media.w - 80;
    int maxh = media.h - 80;
    int dw = w, dh = h;
    char content[256];
    int clen;
    char imgdict[256];

    if (dw > maxw) {
        dh = (int)((long)dh * maxw / dw);
        dw = maxw;
    }
    if (dh > maxh) {
        dw = (int)((long)dw * maxh / dh);
        dh = maxh;
    }

    clen = snprintf(content, sizeof(content),
                    "q\n%d 0 0 %d %d %d cm\n/Im0 Do\nQ\n",
                    dw, dh, (media.w - dw) / 2, (media.h - dh) / 2);

    snprintf(imgdict, sizeof(imgdict),
             "/Type /XObject /Subtype /Image /Width %d /Height %d "
             "/ColorSpace %s /BitsPerComponent 8 /Filter %s%s",
             w, h, colorspace, filter, decode ? decode : "");

    write_preamble(d, 1);
    page_obj(d, 4, 6, 1);
    stream_obj(d, 5, imgdict, data, len);
    stream_obj(d, 6, "", (const unsigned char *)content, (size_t)clen);

    d->next = 7;
    pdf_finish(d);
}

/* ------------------------------------------------------------------ */
/* text pages                                                          */
/* ------------------------------------------------------------------ */

#define TEXT_COLS 90
#define TEXT_LEAD 12
#define TEXT_MARGIN 40

static int winansi(int c)
{
    if (c >= 0x20 && c <= 0x7e)
        return c;
    if (c >= 0xa0 && c <= 0xff)
        return c;
    if (c == '\t')
        return ' ';
    return '?';
}

static void pdf_escape(buf *out, const char *s, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        char c = (char)winansi((unsigned char)s[i]);
        if (c == '(' || c == ')' || c == '\\')
            bput(out, "\\", 1);
        bput(out, &c, 1);
    }
}

static void write_text_pdf(struct pdf *d, const unsigned char *data, size_t len)
{
    int lines_per_page = (media.h - 2 * TEXT_MARGIN) / TEXT_LEAD;
    int total_lines = 0;
    int pages;
    int i;
    size_t pos = 0;

    if (lines_per_page < 1)
        lines_per_page = 1;

    /* Count the wrapped lines first so /Kids and /Count can be written up
     * front instead of patching the page tree afterwards. */
    while (pos < len) {
        size_t n = 0;
        while (pos < len && data[pos] != '\n') {
            pos++;
            n++;
        }
        if (pos < len)
            pos++;
        total_lines += n ? (int)((n + TEXT_COLS - 1) / TEXT_COLS) : 1;
    }
    if (total_lines == 0)
        total_lines = 1;

    pages = (total_lines + lines_per_page - 1) / lines_per_page;
    if (pages < 1)
        pages = 1;

    write_preamble(d, pages);

    pos = 0;
    for (i = 0; i < pages; i++) {
        buf content = { 0 };
        int page_num = 4 + 2 * i;
        int cont_obj = 5 + 2 * i;
        int line = 0;

        bprintf(&content, "BT\n/F1 10 Tf\n%d TL\n1 0 0 1 %d %d Tm\n",
                TEXT_LEAD, TEXT_MARGIN, media.h - TEXT_MARGIN);

        while (pos < len && line < lines_per_page) {
            size_t start = pos, n = 0;

            while (pos < len && data[pos] != '\n') {
                pos++;
                n++;
            }
            if (pos < len)
                pos++;

            if (n == 0) {
                bputs(&content, "T*\n");
                line++;
                continue;
            }

            {
                size_t off = 0;
                while (off < n && line < lines_per_page) {
                    size_t chunk = n - off;
                    if (chunk > TEXT_COLS)
                        chunk = TEXT_COLS;
                    bputs(&content, "(");
                    pdf_escape(&content, (const char *)data + start + off, chunk);
                    bputs(&content, ") Tj\nT*\n");
                    off += chunk;
                    line++;
                }
            }
        }

        bputs(&content, "ET\n");

        page_obj(d, page_num, cont_obj, 0);
        stream_obj(d, cont_obj, "", content.p, content.len);
        free(content.p);
    }

    d->next = 4 + 2 * pages;
    pdf_finish(d);
}

/* ------------------------------------------------------------------ */
/* input classification                                                */
/* ------------------------------------------------------------------ */

static int is_png(const unsigned char *d, size_t n)
{
    static const unsigned char sig[8] = { 0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a };
    return n >= 8 && !memcmp(d, sig, 8);
}

static int is_jpeg(const unsigned char *d, size_t n)
{
    return n >= 3 && d[0] == 0xff && d[1] == 0xd8 && d[2] == 0xff;
}

/*
 * Walk the JPEG marker chain to the first start-of-frame.  We never decode
 * the pixels: DCTDecode passes the entropy-coded data straight through.
 */
static int jpeg_sof(const unsigned char *d, size_t n,
                    int *w, int *h, int *ncomp)
{
    size_t i = 2;

    while (i + 9 < n) {
        unsigned char marker;
        size_t seglen;

        if (d[i] != 0xff) {
            i++;
            continue;
        }
        marker = d[i + 1];
        i += 2;

        if (marker == 0xd8 || marker == 0x01 || (marker >= 0xd0 && marker <= 0xd7))
            continue;
        if (marker == 0xd9 || marker == 0xda)
            return 0;
        if (i + 1 >= n)
            return 0;

        seglen = ((size_t)d[i] << 8) | d[i + 1];
        if (seglen < 2 || i + seglen > n)
            return 0;

        switch (marker) {
        case 0xc0: case 0xc1: case 0xc2: case 0xc3:
        case 0xc5: case 0xc6: case 0xc7:
        case 0xc9: case 0xca: case 0xcb:
        case 0xcd: case 0xce: case 0xcf:
            if (seglen < 8)
                return 0;
            *h = (d[i + 3] << 8) | d[i + 4];
            *w = (d[i + 5] << 8) | d[i + 6];
            *ncomp = d[i + 7];
            return 1;
        default:
            break;
        }
        i += seglen;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* PNG                                                                 */
/* ------------------------------------------------------------------ */

static void write_png_pdf(struct pdf *d, const unsigned char *data, size_t len)
{
    png_image img;
    unsigned char *pixels;
    unsigned char *compressed;
    uLongf clen;
    size_t rawlen;

    memset(&img, 0, sizeof(img));
    img.version = PNG_IMAGE_VERSION;

    if (!png_image_begin_read_from_memory(&img, data, len)) {
        fprintf(stderr, "ERROR: " PROGNAME ": not a readable PNG (%s)\n", img.message);
        exit(1);
    }

    img.format = PNG_FORMAT_RGB;
    rawlen = PNG_IMAGE_SIZE(img);

    pixels = malloc(rawlen);
    if (!pixels) {
        fprintf(stderr, "ERROR: " PROGNAME ": out of memory\n");
        exit(1);
    }
    if (!png_image_finish_read(&img, NULL, pixels, 0, NULL)) {
        fprintf(stderr, "ERROR: " PROGNAME ": not a readable PNG (%s)\n", img.message);
        exit(1);
    }

    clen = compressBound(rawlen);
    compressed = malloc(clen);
    if (!compressed || compress2(compressed, &clen, pixels, rawlen, 6) != Z_OK) {
        fprintf(stderr, "ERROR: " PROGNAME ": zlib compression failed\n");
        exit(1);
    }

    write_image_pdf(d, compressed, clen, "/DeviceRGB", "/FlateDecode", NULL,
                    (int)img.width, (int)img.height);

    free(compressed);
    free(pixels);
}

/* ------------------------------------------------------------------ */

static void write_jpeg_pdf(struct pdf *d, const unsigned char *data, size_t len)
{
    int w = 0, h = 0, ncomp = 0;
    const char *cs;
    const char *decode = NULL;

    if (!jpeg_sof(data, len, &w, &h, &ncomp) || w <= 0 || h <= 0) {
        fprintf(stderr, "ERROR: " PROGNAME ": not a readable JPEG (no SOF marker)\n");
        exit(1);
    }

    switch (ncomp) {
    case 1:
        cs = "/DeviceGray";
        break;
    case 3:
        cs = "/DeviceRGB";
        break;
    case 4:
        cs = "/DeviceCMYK";
        decode = " /Decode [1 0 1 0 1 0 1 0]";
        break;
    default:
        fprintf(stderr, "ERROR: " PROGNAME ": unsupported JPEG with %d components\n", ncomp);
        exit(1);
    }

    write_image_pdf(d, data, len, cs, "/DCTDecode", decode, w, h);
}

/* ------------------------------------------------------------------ */

int main(int argc, char *argv[])
{
    unsigned char *data;
    size_t len;
    struct pdf doc;
    FILE *fp = stdin;

    if (argc < 6) {
        fprintf(stderr, "ERROR: " PROGNAME " job-id user title copies options [file]\n");
        fprintf(stderr, "INFO: This program is a CUPS filter (text/JPEG/PNG to PDF).\n");
        return 1;
    }

    pick_page_size(argv[5]);

    if (argc > 6 && strcmp(argv[6], "-")) {
        fp = fopen(argv[6], "rb");
        if (!fp) {
            fprintf(stderr, "ERROR: " PROGNAME ": cannot open '%s': %s\n",
                    argv[6], strerror(errno));
            return 1;
        }
    }

    data = read_all(fp, &len);
    if (fp != stdin)
        fclose(fp);

    if (!data || len == 0) {
        fprintf(stderr, "ERROR: " PROGNAME ": empty input\n");
        return 1;
    }

    pdf_header(&doc);

    if (is_png(data, len))
        write_png_pdf(&doc, data, len);
    else if (is_jpeg(data, len))
        write_jpeg_pdf(&doc, data, len);
    else
        write_text_pdf(&doc, data, len);

    free(doc.b.p);
    free(data);
    return 0;
}
