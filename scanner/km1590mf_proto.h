// Hardware-independent protocol helpers for the Konica Minolta pagepro 1590MF
// series scanner (Brother BRTWAIN / brscan4 wire format).
//
// Kept separate from the SANE/libusb glue so it can be unit-tested without a
// device.
//
// Copyright 2026 the KonicMinolta1590MF contributors
// GPL-2.0-or-later

#ifndef KM1590MF_PROTO_H
#define KM1590MF_PROTO_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    KM_MODE_LINEART = 0,
    KM_MODE_GRAY = 1,
    KM_MODE_COLOR = 2
} km_mode;

typedef enum {
    KM_SOURCE_FLATBED = 0,
    KM_SOURCE_ADF = 1
} km_source;

typedef struct {
    int resolution;      /* DPI, e.g. 300 */
    km_mode mode;
    km_source source;
    int brightness;      /* -50 .. +50 */
    int contrast;        /* -50 .. +50 */
    int left;            /* scan area in dots */
    int top;
    int right;
    int bottom;
} km_scan_params;

/* Byte buffer with a front offset, so records can be consumed without
 * repeatedly memmoving the whole buffer. */
typedef struct {
    uint8_t *data;
    size_t start;   /* offset of the first live byte */
    size_t len;     /* number of live bytes */
    size_t cap;
} km_buf;

void km_buf_init(km_buf *b);
void km_buf_free(km_buf *b);
int km_buf_append(km_buf *b, const uint8_t *src, size_t n);
void km_buf_consume(km_buf *b, size_t n);
static inline const uint8_t *km_buf_head(const km_buf *b) {
    return b->data + b->start;
}

/* Record parser results.
 *
 * Wire format on the bulk IN endpoint (Brother brscan4 series):
 *
 *   data record:   [header:1 < 0x80][wrapper_len:2 LE][wrapper][count:2 LE][payload]
 *   status record: [status:1 >= 0x80]           (0x84/0x85 carry one extra byte)
 *
 * The header's low bits select the pixel format (header & 0x1C) and the
 * compression (header & 0x03: 2 = PackBits, else uncompressed).
 *
 * Status bytes, as observed on a physical pagepro 1590MF:
 *   0x80  page finished (also the reply to a scan command when the feeder
 *         holds no document -- distinguished by the absence of any data)
 *   0x81  page finished, another page is queued (ADF)
 *   0x82  page finished; followed by a small descriptor record
 *         [len:2 LE][payload] (payload is typically <page:2 LE> 0x84)
 *   0x83  cancelled
 *   0x84/0x85  duplex sync (two bytes)
 *   0xC2  no document (reply to a scan/next-page command on an empty feeder)
 */
enum {
    KM_REC_ERROR = -1,
    KM_REC_NEED_MORE = 0,
    KM_REC_DATA = 1,       /* payload/payload_len valid; consume record_len */
    KM_REC_END_PAGE = 2,   /* 0x80 or 0x82 */
    KM_REC_SKIP = 3,       /* one junk/status byte consumed, call again */
    KM_REC_NEXT_PAGE = 4,  /* 0x81: page finished, another is queued */
    KM_REC_NO_DOC = 5      /* 0xC2: feeder holds no document */
};

/* Parse one record from the front of b.
 * On KM_REC_DATA, *payload points into b (valid until the next append or
 * consume), *record_len is the total record size to consume, and *rec_type
 * receives the data header byte (its low bits encode the pixel format and
 * compression). */
int km_parse_record(km_buf *b, const uint8_t **payload, size_t *payload_len,
                    size_t *record_len, uint8_t *rec_type);

/* PackBits decompression. Writes at most out_len bytes; returns the number
 * of bytes produced. The caller should zero-fill any shortfall. */
size_t km_packbits_decode(const uint8_t *in, size_t in_len,
                          uint8_t *out, size_t out_len);

/* Build the scan start command. Returns the number of bytes written, or 0 if
 * the output buffer is too small. */
size_t km_build_scan_command(const km_scan_params *p, uint8_t *out, size_t cap);

/* Select the document source ("\x1bS\n{FB,ADF}\n\x80"). Returns bytes written
 * or 0 if the buffer is too small. */
size_t km_build_source_command(km_source source, uint8_t *out, size_t cap);

/* Next-page command for the ADF. */
size_t km_build_next_page_command(uint8_t *out, size_t cap);

/* Number of bytes per line for a given mode and pixel width. */
size_t km_bytes_per_line(km_mode mode, unsigned pixels);

#ifdef __cplusplus
}
#endif

#endif /* KM1590MF_PROTO_H */
