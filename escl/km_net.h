// Network transport and page collector for the Konica Minolta pagepro 1590MF
// series scanner, used by the eSCL (AirScan) shim.
//
// This layer talks to the scanner's own brscan-over-TCP service on port 54921
// and needs nothing beyond libc: no libusb, no libjpeg, no SANE.  That keeps
// the eSCL shim a single small binary that cross-compiles for routers.
//
// Copyright 2026 the KonicMinolta1590MF contributors
// GPL-2.0-or-later

#ifndef KM_NET_H
#define KM_NET_H

#include <stddef.h>
#include <stdint.h>

#include "../scanner/km1590mf_proto.h"

#define KMNET_DEFAULT_PORT 54921

typedef struct {
    char host[128];
    int port;
    int fd;
    km_buf rx;
} kmnet;

/* One scanned page, still in the format the device produced. */
typedef struct {
    km_mode mode;
    unsigned dpi;
    unsigned width;   /* pixels */
    unsigned height;  /* rows */
    uint8_t *data;
    size_t len;
    int is_jpeg;      /* 1 = data is a JPEG stream (color mode) */
} km_page;

/* Connect and consume the "+OK 200\r\n" greeting.  Returns 0 on success. */
int kmnet_open(kmnet *n, const char *host, int port);
void kmnet_close(kmnet *n);

/* Issue the command that starts page `page_no` (1-based).  For page 1 this
 * selects the paper source first; for later pages it asks the feeder for the
 * next sheet.  Returns 0 on success. */
int kmnet_begin(kmnet *n, const km_scan_params *p, int page_no);

/* Read one page to completion.
 *   1  a page was collected into *out
 *   0  the feeder is empty (no document)
 *  -1  transport or protocol error
 * On success the caller must release *out with km_page_free(). */
int kmnet_read_page(kmnet *n, const km_scan_params *p, km_page *out);

void km_page_free(km_page *pg);

#endif /* KM_NET_H */
