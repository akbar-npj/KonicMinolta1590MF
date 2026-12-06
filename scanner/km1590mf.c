// SANE backend for the Konica Minolta pagepro 1590MF / 1580MF / bizhub 15 / 16
// scanner (Brother BRTWAIN / brscan4 wire protocol).
//
// The device exposes the scanner on USB interface 1 with a bulk OUT command
// endpoint and a bulk IN data endpoint. This backend talks to it through
// libusb-1.0 and returns standard SANE frames.
//
// Copyright 2026 the KonicMinolta1590MF contributors
// GPL-2.0-or-later

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>

#include <libusb.h>
#include <jpeglib.h>

#include "sane/sane.h"
#include "km1590mf_proto.h"
#include "km1590mf_sane.h"

#define BACKEND_NAME "km1590mf"
#define BACKEND_VERSION "1.0.0"

#define KM_VID 0x132b
#define SCANNER_INTERFACE 1
#define CMD_TIMEOUT_MS 5000
#define READ_TIMEOUT_MS 6000
#define MAX_TIMEOUTS 5

/* Vendor control requests used to open and close a scanner session.  Without
 * the OPEN request the firmware accepts the bulk OUT command but never sends
 * any scan data back (bulk IN simply times out).  See
 * docs/REVERSE_ENGINEERING.md and brscan's OpenDevice()/CloseDevice(). */
#define BREQ_TYPE_VENDOR_IN 0xC0
#define BREQ_OPEN 0x01
#define BREQ_CLOSE 0x02
#define BCOMMAND_SCANNER 0x0002
#define BREQ_LEN 5

/* Network transport.  The MFP's print server exposes the same brscan4 command
 * protocol on TCP 54921; on connect it greets with "+OK 200\r\n" and then
 * behaves exactly like the USB bulk pipe. */
#define KM_NET_PORT 54921
#define KM_NET_GREETING "+OK 200\r\n"
#define KM_NET_GREETING_LEN 9
#define KM_MAX_NET 16
#define KM_NET_NAME_MAX 128

/* Transport-agnostic I/O results (negative values). */
#define KM_IO_TIMEOUT (-1)
#define KM_IO_ERROR (-2)
#define KM_IO_CANCELLED (-3)

typedef struct {
    uint16_t pid;
    const char *model;
    int has_adf;
} km_model;

static const km_model models[] = {
    { 0x20ea, "pagepro 1590MF", 1 },
    { 0x20ec, "pagepro 1580MF", 0 },
    { 0x20eb, "bizhub 16", 1 },
    { 0x20ed, "bizhub 15", 0 },
};

static const km_model *find_model(uint16_t pid) {
    for (size_t i = 0; i < sizeof(models) / sizeof(models[0]); ++i) {
        if (models[i].pid == pid) {
            return &models[i];
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Debug logging                                                       */
/* ------------------------------------------------------------------ */

static int debug_level = 0;

#define DBG(level, ...)                                                     \
    do {                                                                    \
        if (debug_level >= (level)) {                                       \
            fprintf(stderr, "km1590mf: " __VA_ARGS__);                      \
            fputc('\n', stderr);                                            \
        }                                                                   \
    } while (0)

/* ------------------------------------------------------------------ */
/* Options                                                             */
/* ------------------------------------------------------------------ */

enum {
    OPT_NUM_OPTS = 0,
    OPT_MODE,
    OPT_RESOLUTION,
    OPT_SOURCE,
    OPT_BRIGHTNESS,
    OPT_CONTRAST,
    OPT_TL_X,
    OPT_TL_Y,
    OPT_BR_X,
    OPT_BR_Y,
    OPT_PREVIEW,
    NUM_OPTIONS
};

static const char *const mode_list[] = { "Color", "Gray", "Lineart", NULL };
static const char *const source_list[] = { "Flatbed", "ADF", NULL };
static const SANE_Word resolution_list[] = { 5, 100, 150, 200, 300, 600 };
static const SANE_Range brightness_range = { -100, 100, 1 };
static const SANE_Range contrast_range = { -100, 100, 1 };
static const SANE_Range tl_x_range = { 0, SANE_FIX(215.9), 0 };
static const SANE_Range tl_y_range = { 0, SANE_FIX(355.6), 0 };
static const SANE_Range br_x_range = { 0, SANE_FIX(215.9), 0 };
static const SANE_Range br_y_range = { 0, SANE_FIX(355.6), 0 };

static const SANE_Option_Descriptor option_descriptors[NUM_OPTIONS] = {
    [OPT_NUM_OPTS] = {
        .name = "num-options",
        .title = "Number of options",
        .desc = "Read-only option that specifies how many options a specific device supports.",
        .type = SANE_TYPE_INT,
        .unit = SANE_UNIT_NONE,
        .size = sizeof(SANE_Int),
        .cap = SANE_CAP_SOFT_DETECT,
        .constraint_type = SANE_CONSTRAINT_NONE,
    },
    [OPT_MODE] = {
        .name = "mode",
        .title = "Scan mode",
        .desc = "Selects the scan mode (color, grayscale or line art).",
        .type = SANE_TYPE_STRING,
        .unit = SANE_UNIT_NONE,
        .size = 16,
        .cap = SANE_CAP_SOFT_SELECT | SANE_CAP_SOFT_DETECT,
        .constraint_type = SANE_CONSTRAINT_STRING_LIST,
        .constraint.string_list = mode_list,
    },
    [OPT_RESOLUTION] = {
        .name = "resolution",
        .title = "Scan resolution",
        .desc = "Sets the resolution of the scanned image.",
        .type = SANE_TYPE_INT,
        .unit = SANE_UNIT_DPI,
        .size = sizeof(SANE_Int),
        .cap = SANE_CAP_SOFT_SELECT | SANE_CAP_SOFT_DETECT,
        .constraint_type = SANE_CONSTRAINT_WORD_LIST,
        .constraint.word_list = resolution_list,
    },
    [OPT_SOURCE] = {
        .name = "source",
        .title = "Scan source",
        .desc = "Selects the document source (flatbed or automatic document feeder).",
        .type = SANE_TYPE_STRING,
        .unit = SANE_UNIT_NONE,
        .size = 16,
        .cap = SANE_CAP_SOFT_SELECT | SANE_CAP_SOFT_DETECT,
        .constraint_type = SANE_CONSTRAINT_STRING_LIST,
        .constraint.string_list = source_list,
    },
    [OPT_BRIGHTNESS] = {
        .name = "brightness",
        .title = "Brightness",
        .desc = "Controls the brightness of the scanned image.",
        .type = SANE_TYPE_INT,
        .unit = SANE_UNIT_NONE,
        .size = sizeof(SANE_Int),
        .cap = SANE_CAP_SOFT_SELECT | SANE_CAP_SOFT_DETECT,
        .constraint_type = SANE_CONSTRAINT_RANGE,
        .constraint.range = &brightness_range,
    },
    [OPT_CONTRAST] = {
        .name = "contrast",
        .title = "Contrast",
        .desc = "Controls the contrast of the scanned image.",
        .type = SANE_TYPE_INT,
        .unit = SANE_UNIT_NONE,
        .size = sizeof(SANE_Int),
        .cap = SANE_CAP_SOFT_SELECT | SANE_CAP_SOFT_DETECT,
        .constraint_type = SANE_CONSTRAINT_RANGE,
        .constraint.range = &contrast_range,
    },
    [OPT_TL_X] = {
        .name = "tl-x",
        .title = "Top-left x",
        .desc = "Top-left x position of scan area.",
        .type = SANE_TYPE_FIXED,
        .unit = SANE_UNIT_MM,
        .size = sizeof(SANE_Fixed),
        .cap = SANE_CAP_SOFT_SELECT | SANE_CAP_SOFT_DETECT,
        .constraint_type = SANE_CONSTRAINT_RANGE,
        .constraint.range = &tl_x_range,
    },
    [OPT_TL_Y] = {
        .name = "tl-y",
        .title = "Top-left y",
        .desc = "Top-left y position of scan area.",
        .type = SANE_TYPE_FIXED,
        .unit = SANE_UNIT_MM,
        .size = sizeof(SANE_Fixed),
        .cap = SANE_CAP_SOFT_SELECT | SANE_CAP_SOFT_DETECT,
        .constraint_type = SANE_CONSTRAINT_RANGE,
        .constraint.range = &tl_y_range,
    },
    [OPT_BR_X] = {
        .name = "br-x",
        .title = "Bottom-right x",
        .desc = "Bottom-right x position of scan area.",
        .type = SANE_TYPE_FIXED,
        .unit = SANE_UNIT_MM,
        .size = sizeof(SANE_Fixed),
        .cap = SANE_CAP_SOFT_SELECT | SANE_CAP_SOFT_DETECT,
        .constraint_type = SANE_CONSTRAINT_RANGE,
        .constraint.range = &br_x_range,
    },
    [OPT_BR_Y] = {
        .name = "br-y",
        .title = "Bottom-right y",
        .desc = "Bottom-right y position of scan area.",
        .type = SANE_TYPE_FIXED,
        .unit = SANE_UNIT_MM,
        .size = sizeof(SANE_Fixed),
        .cap = SANE_CAP_SOFT_SELECT | SANE_CAP_SOFT_DETECT,
        .constraint_type = SANE_CONSTRAINT_RANGE,
        .constraint.range = &br_y_range,
    },
    [OPT_PREVIEW] = {
        .name = "preview",
        .title = "Preview",
        .desc = "Request a preview-quality scan.",
        .type = SANE_TYPE_BOOL,
        .unit = SANE_UNIT_NONE,
        .size = sizeof(SANE_Bool),
        .cap = SANE_CAP_SOFT_SELECT | SANE_CAP_SOFT_DETECT,
        .constraint_type = SANE_CONSTRAINT_NONE,
    },
};

/* ------------------------------------------------------------------ */
/* Handle                                                              */
/* ------------------------------------------------------------------ */

typedef struct {
    libusb_device_handle *usb;
    int net_fd;        /* >= 0 when using the TCP transport */
    int is_net;
    uint8_t ep_in;
    uint8_t ep_out;
    int claimed;
    int has_adf;
    const char *model;

    /* raw USB bytes awaiting record parsing */
    km_buf rx;

    /* decoded bytes ready for sane_read() */
    uint8_t *out;
    size_t out_len;
    size_t out_pos;
    size_t out_cap;

    /* color: accumulated JPEG fragments for the current page */
    uint8_t *jpeg;
    size_t jpeg_len;
    size_t jpeg_cap;

    /* reusable scanline buffer */
    uint8_t *line;
    size_t line_cap;

    int eof;
    int started;
    int page;
    int timeouts;
    unsigned lines_out;
    int session_open;

    /* current page geometry in pixels */
    unsigned width_px;
    unsigned height_px;

    /* options */
    int mode;          /* index into mode_list */
    int resolution;
    int source;        /* index into source_list */
    int brightness;    /* -100..100 */
    int contrast;      /* -100..100 */
    SANE_Fixed tl_x, tl_y, br_x, br_y;
    int preview;
} km_handle;

/* ------------------------------------------------------------------ */
/* Device list                                                         */
/* ------------------------------------------------------------------ */

static libusb_context *usb_ctx = NULL;
static SANE_Device **device_list = NULL;
static size_t device_count = 0;

static void free_device_list(void) {
    if (!device_list) {
        return;
    }
    for (size_t i = 0; i < device_count; ++i) {
        SANE_Device *d = device_list[i];
        free((void *)d->name);
        free((void *)d->vendor);
        free((void *)d->model);
        free((void *)d->type);
        free(d);
    }
    free(device_list);
    device_list = NULL;
    device_count = 0;
}

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static SANE_Status map_usb_error(int rc) {
    switch (rc) {
    case LIBUSB_ERROR_NO_DEVICE:
    case LIBUSB_ERROR_NOT_FOUND:
        return SANE_STATUS_DEVICE_BUSY;
    case LIBUSB_ERROR_ACCESS:
        return SANE_STATUS_ACCESS_DENIED;
    case LIBUSB_ERROR_BUSY:
        return SANE_STATUS_DEVICE_BUSY;
    case LIBUSB_ERROR_NO_MEM:
        return SANE_STATUS_NO_MEM;
    default:
        return SANE_STATUS_IO_ERROR;
    }
}

/* Transport-agnostic I/O.  Returns the number of bytes transferred (>= 0) or
 * one of KM_IO_TIMEOUT / KM_IO_CANCELLED / KM_IO_ERROR. */
static int km_read(km_handle *h, uint8_t *buf, int len, int timeout_ms) {
    if (h->is_net) {
        struct pollfd pfd;
        pfd.fd = h->net_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr == 0) {
            return KM_IO_TIMEOUT;
        }
        if (pr < 0) {
            return (errno == EINTR) ? KM_IO_CANCELLED : KM_IO_ERROR;
        }
        ssize_t n = recv(h->net_fd, buf, (size_t)len, 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                return KM_IO_TIMEOUT;
            }
            return KM_IO_ERROR;
        }
        if (n == 0) {
            return KM_IO_ERROR; /* peer closed the connection */
        }
        return (int)n;
    }

    int transferred = 0;
    int rc = libusb_bulk_transfer(h->usb, h->ep_in, buf, len, &transferred,
                                  (unsigned int)timeout_ms);
    if (rc == LIBUSB_ERROR_TIMEOUT) {
        return KM_IO_TIMEOUT;
    }
    if (rc == LIBUSB_ERROR_INTERRUPTED) {
        return KM_IO_CANCELLED;
    }
    if (rc < 0) {
        return KM_IO_ERROR;
    }
    return transferred;
}

static int km_write(km_handle *h, const uint8_t *buf, int len, int timeout_ms) {
    if (h->is_net) {
        int sent = 0;
        while (sent < len) {
            struct pollfd pfd;
            pfd.fd = h->net_fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            int pr = poll(&pfd, 1, timeout_ms);
            if (pr == 0) {
                return KM_IO_TIMEOUT;
            }
            if (pr < 0) {
                return (errno == EINTR) ? KM_IO_CANCELLED : KM_IO_ERROR;
            }
            ssize_t n = send(h->net_fd, buf + sent, (size_t)(len - sent),
                             MSG_NOSIGNAL);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return KM_IO_ERROR;
            }
            sent += (int)n;
        }
        return sent;
    }

    int transferred = 0;
    int rc = libusb_bulk_transfer(h->usb, h->ep_out, (unsigned char *)buf, len,
                                  &transferred, (unsigned int)timeout_ms);
    if (rc == LIBUSB_ERROR_TIMEOUT) {
        return KM_IO_TIMEOUT;
    }
    if (rc == LIBUSB_ERROR_INTERRUPTED) {
        return KM_IO_CANCELLED;
    }
    if (rc < 0) {
        return KM_IO_ERROR;
    }
    return transferred;
}

static SANE_Status write_command(km_handle *h, const uint8_t *buf, size_t len) {
    int rc = km_write(h, buf, (int)len, CMD_TIMEOUT_MS);
    if (rc < 0 || (size_t)rc != len) {
        DBG(0, "command write failed (%d/%zu)", rc, len);
        return SANE_STATUS_IO_ERROR;
    }
    return SANE_STATUS_GOOD;
}

/* Wait until at least one status byte is buffered.  Returns the first byte,
 * or -1 if nothing arrived within timeout_ms.  Zero-length bulk reads are the
 * device's normal "not ready yet" reply and are retried. */
static int wait_status_byte(km_handle *h, int timeout_ms) {
    uint8_t tmp[512];
    int tries = timeout_ms / 200 + 1;

    for (int i = 0; i < tries; ++i) {
        if (h->rx.len > 0) {
            return km_buf_head(&h->rx)[0];
        }
        int transferred = 0;
        int rc = km_read(h, tmp, sizeof(tmp), 200);
        if (rc == KM_IO_TIMEOUT || rc == KM_IO_CANCELLED) {
            continue;
        }
        if (rc < 0) {
            DBG(1, "status read failed");
            return -1;
        }
        transferred = rc;
        if (transferred > 0) {
            if (km_buf_append(&h->rx, tmp, (size_t)transferred) < 0) {
                return -1;
            }
            return km_buf_head(&h->rx)[0];
        }
        usleep(2000);
    }
    return -1;
}

static int out_append(km_handle *h, const uint8_t *src, size_t n) {
    if (h->out_len + n > h->out_cap) {
        size_t cap = h->out_cap ? h->out_cap : 65536;
        while (cap < h->out_len + n) {
            cap *= 2;
        }
        uint8_t *p = realloc(h->out, cap);
        if (!p) {
            return -1;
        }
        h->out = p;
        h->out_cap = cap;
    }
    memcpy(h->out + h->out_len, src, n);
    h->out_len += n;
    return 0;
}

static int jpeg_append(km_handle *h, const uint8_t *src, size_t n) {
    if (h->jpeg_len + n > h->jpeg_cap) {
        size_t cap = h->jpeg_cap ? h->jpeg_cap : 65536;
        while (cap < h->jpeg_len + n) {
            cap *= 2;
        }
        uint8_t *p = realloc(h->jpeg, cap);
        if (!p) {
            return -1;
        }
        h->jpeg = p;
        h->jpeg_cap = cap;
    }
    memcpy(h->jpeg + h->jpeg_len, src, n);
    h->jpeg_len += n;
    return 0;
}

static int ensure_line(km_handle *h, size_t n) {
    if (h->line_cap >= n) {
        return 0;
    }
    uint8_t *p = realloc(h->line, n);
    if (!p) {
        return -1;
    }
    h->line = p;
    h->line_cap = n;
    return 0;
}

static km_mode current_km_mode(const km_handle *h) {
    switch (h->mode) {
    case 0: return KM_MODE_COLOR;
    case 1: return KM_MODE_GRAY;
    default: return KM_MODE_LINEART;
    }
}

static km_source current_km_source(const km_handle *h) {
    return h->source == 1 ? KM_SOURCE_ADF : KM_SOURCE_FLATBED;
}

/* Any change that invalidates the current ADF job must force the next
 * sane_start() to send a full command instead of a "next page" command. */
static void reset_page_state(km_handle *h) {
    h->page = 0;
    h->started = 0;
}

static unsigned mm_to_dots(double mm, int dpi) {
    double v = mm / 25.4 * dpi;
    if (v < 0) {
        v = 0;
    }
    return (unsigned)(v + 0.5);
}

static void compute_dimensions(km_handle *h) {
    double wmm = SANE_UNFIX(h->br_x) - SANE_UNFIX(h->tl_x);
    double hmm = SANE_UNFIX(h->br_y) - SANE_UNFIX(h->tl_y);
    if (wmm < 0.5) {
        wmm = 0.5;
    }
    if (hmm < 0.5) {
        hmm = 0.5;
    }
    h->width_px = mm_to_dots(wmm, h->resolution);
    h->height_px = mm_to_dots(hmm, h->resolution);
    if (h->width_px == 0) {
        h->width_px = 1;
    }
    if (h->height_px == 0) {
        h->height_px = 1;
    }
}

/* Decode the accumulated JPEG into h->out, cropped/padded to the dimensions
 * that were reported by sane_get_parameters(). */
struct km_jpeg_error {
    struct jpeg_error_mgr pub;
    jmp_buf jump;
};

static void km_jpeg_error_exit(j_common_ptr cinfo) {
    struct km_jpeg_error *e = (struct km_jpeg_error *)cinfo->err;
    char msg[JMSG_LENGTH_MAX];
    (*cinfo->err->format_message)(cinfo, msg);
    DBG(1, "JPEG decode error: %s", msg);
    longjmp(e->jump, 1);
}

static void km_jpeg_emit_message(j_common_ptr cinfo, int level) {
    (void)cinfo;
    (void)level;
    /* The scanner's JPEG stream can trigger a spurious "premature end of data
     * segment" warning even though every scanline decodes; keep libjpeg's
     * chatter off the frontend's stderr. */
}

static SANE_Status decode_color_page(km_handle *h) {
    struct jpeg_decompress_struct cinfo;
    struct km_jpeg_error jerr;
    /* volatile: these are live across setjmp()/longjmp(). */
    unsigned char *volatile rgb = NULL;
    volatile int created = 0;
    volatile int ok = 0;

    if (h->jpeg_len < 4) {
        DBG(1, "color page has no JPEG data");
        return SANE_STATUS_IO_ERROR;
    }
    DBG(2, "color page: %zu JPEG bytes, tail %02x %02x %02x %02x",
        h->jpeg_len, h->jpeg[h->jpeg_len - 4], h->jpeg[h->jpeg_len - 3],
        h->jpeg[h->jpeg_len - 2], h->jpeg[h->jpeg_len - 1]);

    memset(&cinfo, 0, sizeof(cinfo));
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = km_jpeg_error_exit;
    jerr.pub.emit_message = km_jpeg_emit_message;

    if (setjmp(jerr.jump)) {
        if (created) {
            jpeg_destroy_decompress(&cinfo);
        }
        free(rgb);
        return SANE_STATUS_IO_ERROR;
    }

    jpeg_create_decompress(&cinfo);
    created = 1;
    jpeg_mem_src(&cinfo, h->jpeg, (unsigned long)h->jpeg_len);

    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        DBG(1, "JPEG header parse failed");
        goto done;
    }
    cinfo.out_color_space = JCS_RGB;
    if (!jpeg_start_decompress(&cinfo)) {
        DBG(1, "JPEG start_decompress failed");
        goto done;
    }

    unsigned jw = cinfo.output_width;
    unsigned jh = cinfo.output_height;
    if (jw == 0 || jh == 0 || jw > 20000 || jh > 30000) {
        DBG(1, "refusing implausible JPEG dimensions %ux%u", jw, jh);
        goto done;
    }
    unsigned jbpl = jw * 3;
    rgb = calloc((size_t)jw * jh, 3);
    if (!rgb) {
        goto done;
    }
    while (cinfo.output_scanline < jh) {
        JSAMPROW row = rgb + (size_t)cinfo.output_scanline * jbpl;
        if (jpeg_read_scanlines(&cinfo, &row, 1) != 1) {
            DBG(1, "JPEG scanline read failed");
            goto done;
        }
    }

    {
        unsigned ew = h->width_px;
        unsigned eh = h->height_px;
        size_t ebpl = (size_t)ew * 3;
        if (jw != ew || jh != eh) {
            DBG(1, "JPEG is %ux%u, requested %ux%u; cropping/padding",
                jw, jh, ew, eh);
        }
        uint8_t *dst = calloc((size_t)eh, ebpl);
        if (!dst) {
            goto done;
        }
        unsigned copy_w = jw < ew ? jw : ew;
        unsigned copy_h = jh < eh ? jh : eh;
        for (unsigned y = 0; y < copy_h; ++y) {
            memcpy(dst + (size_t)y * ebpl, rgb + (size_t)y * jbpl,
                   (size_t)copy_w * 3);
        }
        free(h->out);
        h->out = dst;
        h->out_len = (size_t)eh * ebpl;
        h->out_pos = 0;
        h->out_cap = h->out_len;
    }

    ok = 1;

done:
    if (created) {
        jpeg_destroy_decompress(&cinfo);
    }
    free(rgb);
    return ok ? SANE_STATUS_GOOD : SANE_STATUS_IO_ERROR;
}

static SANE_Status finish_page(km_handle *h) {
    h->eof = 1;
    if (current_km_mode(h) == KM_MODE_COLOR && h->jpeg_len > 0) {
        SANE_Status st = decode_color_page(h);
        if (st != SANE_STATUS_GOOD) {
            return st;
        }
    } else if (current_km_mode(h) != KM_MODE_COLOR &&
               h->lines_out < h->height_px) {
        /* The scanner can stop before the requested height when the trailing
         * lines are blank; pad with white so the caller sees a full page. */
        size_t bpl = km_bytes_per_line(current_km_mode(h), h->width_px);
        if (ensure_line(h, bpl) < 0) {
            return SANE_STATUS_NO_MEM;
        }
        /* White: 0x00 for 1-bit line art (1 = black), 0xFF for 8-bit gray. */
        memset(h->line, current_km_mode(h) == KM_MODE_LINEART ? 0x00 : 0xFF,
               bpl);
        while (h->lines_out < h->height_px) {
            if (out_append(h, h->line, bpl) < 0) {
                return SANE_STATUS_NO_MEM;
            }
            ++h->lines_out;
        }
    }
    return (h->out_pos < h->out_len) ? SANE_STATUS_GOOD : SANE_STATUS_EOF;
}

static SANE_Status handle_payload(km_handle *h, const uint8_t *payload,
                                  size_t plen, uint8_t rtype) {
    if (current_km_mode(h) == KM_MODE_COLOR) {
        if (jpeg_append(h, payload, plen) < 0) {
            return SANE_STATUS_NO_MEM;
        }
        return SANE_STATUS_GOOD;
    }

    if (h->lines_out >= h->height_px) {
        return SANE_STATUS_GOOD; /* ignore excess lines */
    }

    size_t bpl = km_bytes_per_line(current_km_mode(h), h->width_px);
    if (ensure_line(h, bpl) < 0) {
        return SANE_STATUS_NO_MEM;
    }
    memset(h->line, 0, bpl);
    if ((rtype & 0x03) == 0x02) {
        /* PackBits-compressed line. */
        km_packbits_decode(payload, plen, h->line, bpl);
    } else {
        /* Uncompressed line: copy as many bytes as fit. */
        size_t n = plen < bpl ? plen : bpl;
        memcpy(h->line, payload, n);
    }
    /* The scanner's line-art bits already match SANE/PBM polarity (1 = black),
     * so no inversion is needed here. */
    if (out_append(h, h->line, bpl) < 0) {
        return SANE_STATUS_NO_MEM;
    }
    ++h->lines_out;
    return SANE_STATUS_GOOD;
}

/* Read from the device until at least one byte is available in h->out, or
 * the page ends. */
static SANE_Status fill_output(km_handle *h) {
    uint8_t tmp[32768];

    for (;;) {
        for (;;) {
            const uint8_t *payload = NULL;
            size_t plen = 0;
            size_t rlen = 0;
            uint8_t rtype = 0;
            int r = km_parse_record(&h->rx, &payload, &plen, &rlen, &rtype);

            if (r == KM_REC_NEED_MORE) {
                break;
            }
            if (r == KM_REC_SKIP) {
                continue;
            }
            if (r == KM_REC_END_PAGE || r == KM_REC_NEXT_PAGE) {
                /* 0x80/0x81/0x82 all mean "this page is finished".  Whether
                 * the feeder holds another sheet is discovered by trying the
                 * next-page command, not by the status code. */
                return finish_page(h);
            }
            if (r == KM_REC_NO_DOC) {
                DBG(2, "feeder reports no document");
                if (h->lines_out == 0) {
                    return SANE_STATUS_EOF;
                }
                return finish_page(h);
            }
            if (r == KM_REC_DATA) {
                SANE_Status st = handle_payload(h, payload, plen, rtype);
                km_buf_consume(&h->rx, rlen);
                if (st != SANE_STATUS_GOOD) {
                    return st;
                }
                if (h->out_pos < h->out_len) {
                    return SANE_STATUS_GOOD;
                }
                continue;
            }
            return SANE_STATUS_IO_ERROR;
        }

        int transferred = 0;
        int rc = km_read(h, tmp, sizeof(tmp), READ_TIMEOUT_MS);
        if (rc == KM_IO_TIMEOUT) {
            if (++h->timeouts > MAX_TIMEOUTS) {
                DBG(1, "too many read timeouts");
                return SANE_STATUS_IO_ERROR;
            }
            if (h->rx.len == 0 && h->jpeg_len == 0 &&
                h->out_pos == h->out_len && h->lines_out > 0) {
                /* The device simply stopped sending: treat as end of page. */
                return finish_page(h);
            }
            if (h->lines_out > 0 && h->out_pos == h->out_len &&
                h->rx.len > 0 && h->rx.len <= 8 &&
                km_buf_head(&h->rx)[0] >= 0x80) {
                /* A page marker arrived without its descriptor record.  Drop
                 * the stray status and finish the page. */
                km_buf_consume(&h->rx, h->rx.len);
                return finish_page(h);
            }
            continue;
        }
        if (rc == KM_IO_CANCELLED) {
            return SANE_STATUS_CANCELLED;
        }
        if (rc < 0) {
            DBG(1, "read failed");
            return SANE_STATUS_IO_ERROR;
        }
        transferred = rc;
        h->timeouts = 0;
        if (transferred > 0) {
            if (km_buf_append(&h->rx, tmp, (size_t)transferred) < 0) {
                return SANE_STATUS_NO_MEM;
            }
        } else {
            /* Zero-length reads are the device's normal "not ready yet"
             * response while the lamp/motor spin up.  Yield briefly instead
             * of hammering the bus. */
            usleep(2000);
        }
    }
}

/* ------------------------------------------------------------------ */
/* SANE API                                                            */
/* ------------------------------------------------------------------ */

SANE_Status sane_km1590mf_init(SANE_Int *version_code,
                               SANE_Auth_Callback authorize) {
    (void)authorize;

    const char *dbg = getenv("SANE_DEBUG_KM1590MF");
    if (dbg) {
        debug_level = atoi(dbg);
    }
    if (debug_level <= 0) {
        const char *all = getenv("SANE_DEBUG");
        if (all) {
            debug_level = atoi(all);
        }
    }

    if (version_code) {
        *version_code = SANE_VERSION_CODE(SANE_CURRENT_MAJOR,
                                          SANE_CURRENT_MINOR, 0);
    }

    if (!usb_ctx) {
        int rc = libusb_init(&usb_ctx);
        if (rc < 0) {
            DBG(0, "libusb_init failed: %s", libusb_error_name(rc));
            usb_ctx = NULL;
            return map_usb_error(rc);
        }
    }

    DBG(1, "backend %s %s initialized", BACKEND_NAME, BACKEND_VERSION);
    return SANE_STATUS_GOOD;
}

void sane_km1590mf_exit(void) {
    free_device_list();
    if (usb_ctx) {
        libusb_exit(usb_ctx);
        usb_ctx = NULL;
    }
}

/* Collect network scanner targets from the KM1590MF_NET environment variable
 * (comma/space separated) and from <configdir>/km1590mf.conf, where each line
 * is "net <host>[:port]" or "tcp <host>[:port]". */
static int net_target_seen(char targets[][KM_NET_NAME_MAX], int count,
                           const char *t) {
    for (int i = 0; i < count; ++i) {
        if (strcmp(targets[i], t) == 0) {
            return 1;
        }
    }
    return 0;
}

static void add_net_target(char targets[][KM_NET_NAME_MAX], int *count,
                           const char *t) {
    while (*t == ' ' || *t == '\t') {
        ++t;
    }
    size_t n = strlen(t);
    while (n > 0 && (t[n - 1] == ' ' || t[n - 1] == '\t' ||
                     t[n - 1] == '\r' || t[n - 1] == '\n')) {
        --n;
    }
    if (n == 0 || n >= KM_NET_NAME_MAX || *count >= KM_MAX_NET) {
        return;
    }
    char tmp[KM_NET_NAME_MAX];
    memcpy(tmp, t, n);
    tmp[n] = '\0';
    if (net_target_seen(targets, *count, tmp)) {
        return;
    }
    strcpy(targets[*count], tmp);
    ++*count;
}

static int collect_net_targets(char targets[][KM_NET_NAME_MAX]) {
    int count = 0;

    const char *env = getenv("KM1590MF_NET");
    if (env && env[0]) {
        char buf[512];
        snprintf(buf, sizeof(buf), "%s", env);
        char *save = NULL;
        for (char *tok = strtok_r(buf, ", \t", &save); tok;
             tok = strtok_r(NULL, ", \t", &save)) {
            add_net_target(targets, &count, tok);
        }
    }

    const char *dir = getenv("SANE_CONFIG_DIR");
    if (!dir || !dir[0]) {
        dir = "/etc/sane.d";
    }
    char path[512];
    snprintf(path, sizeof(path), "%s/km1590mf.conf", dir);
    FILE *fp = fopen(path, "r");
    if (fp) {
        char line[256];
        while (fgets(line, sizeof(line), fp)) {
            char *hash = strchr(line, '#');
            if (hash) {
                *hash = '\0';
            }
            char *p = line;
            while (*p == ' ' || *p == '\t') {
                ++p;
            }
            if ((strncmp(p, "net", 3) == 0 || strncmp(p, "tcp", 3) == 0) &&
                (p[3] == ' ' || p[3] == '\t')) {
                add_net_target(targets, &count, p + 3);
            }
        }
        fclose(fp);
    }
    return count;
}

SANE_Status sane_km1590mf_get_devices(const SANE_Device ***list,
                                      SANE_Bool local_only) {
    (void)local_only;

    free_device_list();

    char net_targets[KM_MAX_NET][KM_NET_NAME_MAX];
    int net_count = collect_net_targets(net_targets);

    /* USB enumeration is best effort: network devices must still be listed if
     * libusb is unavailable. */
    if (!usb_ctx) {
        sane_km1590mf_init(NULL, NULL);
    }

    libusb_device **devs = NULL;
    ssize_t n = 0;
    if (usb_ctx) {
        n = libusb_get_device_list(usb_ctx, &devs);
        if (n < 0) {
            n = 0;
            devs = NULL;
        }
    }

    size_t count = 0;
    for (ssize_t i = 0; i < n; ++i) {
        struct libusb_device_descriptor desc;
        if (libusb_get_device_descriptor(devs[i], &desc) < 0) {
            continue;
        }
        if (desc.idVendor == KM_VID && find_model(desc.idProduct)) {
            ++count;
        }
    }

    SANE_Device **arr = calloc(count + (size_t)net_count + 1, sizeof(*arr));
    if (!arr) {
        if (devs) {
            libusb_free_device_list(devs, 1);
        }
        return SANE_STATUS_NO_MEM;
    }

    size_t k = 0;
    for (ssize_t i = 0; i < n; ++i) {
        struct libusb_device_descriptor desc;
        if (libusb_get_device_descriptor(devs[i], &desc) < 0) {
            continue;
        }
        if (desc.idVendor != KM_VID) {
            continue;
        }
        const km_model *m = find_model(desc.idProduct);
        if (!m) {
            continue;
        }

        char name[64];
        /* The SANE dll layer prepends "<backend>:" itself, so return a bare
         * device name here. */
        snprintf(name, sizeof(name), "libusb:%03d:%03d",
                 libusb_get_bus_number(devs[i]),
                 libusb_get_device_address(devs[i]));

        SANE_Device *d = calloc(1, sizeof(*d));
        if (!d) {
            libusb_free_device_list(devs, 1);
            free(arr);
            return SANE_STATUS_NO_MEM;
        }
        d->name = strdup(name);
        d->vendor = strdup("KONICA MINOLTA");
        d->model = strdup(m->model);
        d->type = strdup("flatbed scanner");
        if (!d->name || !d->vendor || !d->model || !d->type) {
            free((void *)d->name);
            free((void *)d->vendor);
            free((void *)d->model);
            free((void *)d->type);
            free(d);
            libusb_free_device_list(devs, 1);
            free(arr);
            return SANE_STATUS_NO_MEM;
        }
        arr[k++] = d;
    }

    if (devs) {
        libusb_free_device_list(devs, 1);
    }

    for (int i = 0; i < net_count; ++i) {
        char name[KM_NET_NAME_MAX + 8];
        snprintf(name, sizeof(name), "tcp:%.*s", KM_NET_NAME_MAX - 1,
                 net_targets[i]);

        SANE_Device *d = calloc(1, sizeof(*d));
        if (!d) {
            free(arr);
            return SANE_STATUS_NO_MEM;
        }
        d->name = strdup(name);
        d->vendor = strdup("KONICA MINOLTA");
        d->model = strdup("pagepro 1590MF (network)");
        d->type = strdup("flatbed scanner");
        if (!d->name || !d->vendor || !d->model || !d->type) {
            free((void *)d->name);
            free((void *)d->vendor);
            free((void *)d->model);
            free((void *)d->type);
            free(d);
            free(arr);
            return SANE_STATUS_NO_MEM;
        }
        arr[k++] = d;
    }
    arr[k] = NULL;

    device_list = arr;
    device_count = k;
    if (list) {
        *list = (const SANE_Device **)arr;
    }
    return SANE_STATUS_GOOD;
}

static libusb_device *find_usb_device(int want_bus, int want_addr,
                                      const km_model **model_out) {
    libusb_device **devs = NULL;
    ssize_t n = libusb_get_device_list(usb_ctx, &devs);
    if (n < 0) {
        return NULL;
    }

    libusb_device *found = NULL;
    for (ssize_t i = 0; i < n; ++i) {
        struct libusb_device_descriptor desc;
        if (libusb_get_device_descriptor(devs[i], &desc) < 0) {
            continue;
        }
        if (desc.idVendor != KM_VID) {
            continue;
        }
        const km_model *m = find_model(desc.idProduct);
        if (!m) {
            continue;
        }
        int bus = libusb_get_bus_number(devs[i]);
        int addr = libusb_get_device_address(devs[i]);
        if (want_bus >= 0 && (bus != want_bus || addr != want_addr)) {
            continue;
        }
        found = devs[i];
        if (model_out) {
            *model_out = m;
        }
        break;
    }

    if (found) {
        libusb_ref_device(found);
    }
    libusb_free_device_list(devs, 1);
    return found;
}

/* Open a scanner session. The firmware only streams scan data after this
 * vendor request; the reply must be the 5-byte descriptor
 * 05 10 01 02 00 (length, type, request, command). */
static int km_open_session(km_handle *h) {
    uint8_t data[BREQ_LEN];

    /* The TCP transport has no vendor control channel; the +OK greeting read
     * during connect already established the session. */
    if (h->is_net) {
        return 0;
    }

    int rc = libusb_control_transfer(
        h->usb,
        LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_ENDPOINT_IN, /* 0xC0 */
        BREQ_OPEN, BCOMMAND_SCANNER, 0, data, sizeof(data), CMD_TIMEOUT_MS);
    if (rc < 0) {
        DBG(0, "open-session control transfer failed: %s",
            libusb_error_name(rc));
        return rc;
    }
    if (rc != BREQ_LEN || data[0] != BREQ_LEN || data[1] != 0x10 ||
        data[2] != BREQ_OPEN ||
        (uint16_t)(data[3] | (data[4] << 8)) != BCOMMAND_SCANNER) {
        DBG(0, "open-session reply unexpected (rc=%d %02x %02x %02x %02x %02x)",
            rc, data[0], data[1], data[2], data[3], data[4]);
        return LIBUSB_ERROR_IO;
    }
    return 0;
}

static void km_close_session(km_handle *h) {
    uint8_t data[BREQ_LEN];

    if (!h->session_open) {
        return;
    }
    if (h->is_net) {
        h->session_open = 0;
        return;
    }
    int rc = libusb_control_transfer(
        h->usb,
        LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_ENDPOINT_IN,
        BREQ_CLOSE, BCOMMAND_SCANNER, 0, data, sizeof(data), CMD_TIMEOUT_MS);
    if (rc < 0) {
        DBG(1, "close-session control transfer failed: %s",
            libusb_error_name(rc));
    }
    h->session_open = 0;

    /* The firmware needs a moment to tear down the session; without it the
     * next open can hang with zero bytes on the bulk IN endpoint. */
    usleep(200 * 1000);
}

static int find_endpoints(libusb_device *dev, uint8_t *ep_in,
                          uint8_t *ep_out) {
    struct libusb_config_descriptor *cfg = NULL;
    int ok = 0;

    if (libusb_get_active_config_descriptor(dev, &cfg) < 0) {
        return 0;
    }

    for (int i = 0; i < cfg->bNumInterfaces && !ok; ++i) {
        const struct libusb_interface *intf = &cfg->interface[i];
        for (int a = 0; a < intf->num_altsetting && !ok; ++a) {
            const struct libusb_interface_descriptor *id = &intf->altsetting[a];
            if (id->bInterfaceNumber != SCANNER_INTERFACE) {
                continue;
            }
            for (int e = 0; e < id->bNumEndpoints; ++e) {
                const struct libusb_endpoint_descriptor *ep = &id->endpoint[e];
                if ((ep->bmAttributes & 0x03) != LIBUSB_TRANSFER_TYPE_BULK) {
                    continue;
                }
                if (ep->bEndpointAddress & LIBUSB_ENDPOINT_IN) {
                    *ep_in = ep->bEndpointAddress;
                } else {
                    *ep_out = ep->bEndpointAddress;
                }
            }
            if (*ep_in && *ep_out) {
                ok = 1;
            }
        }
    }

    libusb_free_config_descriptor(cfg);
    return ok;
}

/* Connect to a networked scanner: tcp:<host>[:port].  The device greets with
 * "+OK 200\r\n" and then speaks the same brscan4 protocol as USB. */
static SANE_Status open_net(const char *target, SANE_Handle *handle) {
    char host[256];
    int port = KM_NET_PORT;
    const char *colon = strrchr(target, ':');

    if (colon) {
        size_t hl = (size_t)(colon - target);
        if (hl == 0 || hl >= sizeof(host)) {
            return SANE_STATUS_INVAL;
        }
        memcpy(host, target, hl);
        host[hl] = '\0';
        port = atoi(colon + 1);
    } else {
        if (strlen(target) >= sizeof(host)) {
            return SANE_STATUS_INVAL;
        }
        strcpy(host, target);
    }
    if (host[0] == '\0' || port <= 0 || port > 65535) {
        return SANE_STATUS_INVAL;
    }

    struct addrinfo hints;
    struct addrinfo *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    char portstr[16];
    snprintf(portstr, sizeof(portstr), "%d", port);
    int gai = getaddrinfo(host, portstr, &hints, &res);
    if (gai != 0) {
        DBG(0, "resolve %s failed: %s", host, gai_strerror(gai));
        return SANE_STATUS_INVAL;
    }

    int fd = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            continue;
        }
        int flags = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        int rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (rc < 0 && errno == EINPROGRESS) {
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            if (poll(&pfd, 1, 5000) == 1) {
                int err = 0;
                socklen_t elen = sizeof(err);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) == 0 &&
                    err == 0) {
                    rc = 0;
                }
            }
        }
        if (rc == 0) {
            fcntl(fd, F_SETFL, flags);
            break;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) {
        DBG(0, "connect to %s:%d failed", host, port);
        return SANE_STATUS_IO_ERROR;
    }

    km_handle *h = calloc(1, sizeof(*h));
    if (!h) {
        close(fd);
        return SANE_STATUS_NO_MEM;
    }
    km_buf_init(&h->rx);
    h->usb = NULL;
    h->is_net = 1;
    h->net_fd = fd;
    h->has_adf = 1;
    h->model = "pagepro 1590MF";
    h->mode = 0;              /* Color */
    h->resolution = 300;
    h->source = 0;            /* Flatbed */
    h->brightness = 0;
    h->contrast = 0;
    h->tl_x = 0;
    h->tl_y = 0;
    h->br_x = SANE_FIX(210.0); /* A4 */
    h->br_y = SANE_FIX(297.0);

    /* Read the greeting. */
    char greet[32];
    int got = 0;
    int wait = 5000;
    while (got < KM_NET_GREETING_LEN && wait > 0) {
        int n = km_read(h, (uint8_t *)greet + got,
                        KM_NET_GREETING_LEN - got, 500);
        if (n == KM_IO_TIMEOUT) {
            wait -= 500;
            continue;
        }
        if (n <= 0) {
            break;
        }
        got += n;
    }
    if (got != KM_NET_GREETING_LEN ||
        memcmp(greet, KM_NET_GREETING, KM_NET_GREETING_LEN) != 0) {
        DBG(0, "network greeting missing or invalid");
        close(fd);
        km_buf_free(&h->rx);
        free(h);
        return SANE_STATUS_IO_ERROR;
    }

    h->session_open = 1;
    DBG(1, "opened %s over tcp %s:%d", h->model, host, port);
    *handle = h;
    return SANE_STATUS_GOOD;
}

SANE_Status sane_km1590mf_open(SANE_String_Const devicename,
                               SANE_Handle *handle) {
    if (!handle) {
        return SANE_STATUS_INVAL;
    }
    *handle = NULL;

    const char *spec = devicename ? devicename : "";
    if (strncmp(spec, BACKEND_NAME ":", strlen(BACKEND_NAME) + 1) == 0) {
        spec += strlen(BACKEND_NAME) + 1;
    }

    /* Network devices do not need libusb at all. */
    if (strncmp(spec, "tcp:", 4) == 0) {
        return open_net(spec + 4, handle);
    }

    if (!usb_ctx && sane_km1590mf_init(NULL, NULL) != SANE_STATUS_GOOD) {
        return SANE_STATUS_IO_ERROR;
    }

    int want_bus = -1;
    int want_addr = -1;
    if (strncmp(spec, "libusb:", 7) == 0) {
        if (sscanf(spec + 7, "%d:%d", &want_bus, &want_addr) != 2) {
            return SANE_STATUS_INVAL;
        }
    } else if (spec[0] != '\0') {
        return SANE_STATUS_INVAL;
    }

    const km_model *model = NULL;
    libusb_device *dev = find_usb_device(want_bus, want_addr, &model);
    if (!dev) {
        return SANE_STATUS_INVAL;
    }

    km_handle *h = calloc(1, sizeof(*h));
    if (!h) {
        libusb_unref_device(dev);
        return SANE_STATUS_NO_MEM;
    }
    km_buf_init(&h->rx);
    h->has_adf = model ? model->has_adf : 1;
    h->model = model ? model->model : "pagepro 1590MF";
    h->mode = 0;              /* Color */
    h->resolution = 300;
    h->source = 0;            /* Flatbed */
    h->brightness = 0;
    h->contrast = 0;
    h->tl_x = 0;
    h->tl_y = 0;
    h->br_x = SANE_FIX(210.0); /* A4 */
    h->br_y = SANE_FIX(297.0);

    int rc = libusb_open(dev, &h->usb);
    libusb_unref_device(dev);
    if (rc < 0) {
        DBG(0, "libusb_open failed: %s", libusb_error_name(rc));
        free(h);
        return map_usb_error(rc);
    }

    if (libusb_kernel_driver_active(h->usb, SCANNER_INTERFACE) == 1) {
        libusb_detach_kernel_driver(h->usb, SCANNER_INTERFACE);
    }
    rc = libusb_claim_interface(h->usb, SCANNER_INTERFACE);
    if (rc < 0) {
        DBG(0, "claim interface %d failed: %s", SCANNER_INTERFACE,
            libusb_error_name(rc));
        libusb_close(h->usb);
        free(h);
        return map_usb_error(rc);
    }
    h->claimed = 1;

    if (!find_endpoints(libusb_get_device(h->usb), &h->ep_in, &h->ep_out)) {
        DBG(0, "bulk endpoints not found on interface %d", SCANNER_INTERFACE);
        libusb_release_interface(h->usb, SCANNER_INTERFACE);
        libusb_close(h->usb);
        free(h);
        return SANE_STATUS_IO_ERROR;
    }

    if (km_open_session(h) < 0) {
        libusb_release_interface(h->usb, SCANNER_INTERFACE);
        libusb_close(h->usb);
        free(h);
        return SANE_STATUS_IO_ERROR;
    }
    h->session_open = 1;

    DBG(1, "opened %s (in=0x%02x out=0x%02x)", h->model, h->ep_in, h->ep_out);
    *handle = h;
    return SANE_STATUS_GOOD;
}

void sane_km1590mf_close(SANE_Handle handle) {
    km_handle *h = handle;
    if (!h) {
        return;
    }
    if (h->is_net) {
        km_close_session(h);
        if (h->net_fd >= 0) {
            close(h->net_fd);
        }
    } else if (h->usb) {
        if (h->claimed) {
            km_close_session(h);
            libusb_release_interface(h->usb, SCANNER_INTERFACE);
        }
        libusb_close(h->usb);
    }
    km_buf_free(&h->rx);
    free(h->out);
    free(h->jpeg);
    free(h->line);
    free(h);
}

const SANE_Option_Descriptor *
sane_km1590mf_get_option_descriptor(SANE_Handle handle, SANE_Int option) {
    (void)handle;
    if (option < 0 || option >= NUM_OPTIONS) {
        return NULL;
    }
    return &option_descriptors[option];
}

static SANE_Status set_string_option(int *slot, const char *const *choices,
                                     const char *value, SANE_Int *info) {
    for (int i = 0; choices[i]; ++i) {
        if (strcmp(choices[i], value) == 0) {
            if (*slot != i) {
                *slot = i;
                if (info) {
                    *info |= SANE_INFO_RELOAD_PARAMS;
                }
            }
            return SANE_STATUS_GOOD;
        }
    }
    return SANE_STATUS_INVAL;
}

SANE_Status sane_km1590mf_control_option(SANE_Handle handle, SANE_Int option,
                                         SANE_Action action, void *value,
                                         SANE_Int *info) {
    km_handle *h = handle;
    if (!h || option < 0 || option >= NUM_OPTIONS) {
        return SANE_STATUS_INVAL;
    }
    if (info) {
        *info = 0;
    }

    if (action == SANE_ACTION_SET_AUTO) {
        switch (option) {
        case OPT_BRIGHTNESS:
            h->brightness = 0;
            return SANE_STATUS_GOOD;
        case OPT_CONTRAST:
            h->contrast = 0;
            return SANE_STATUS_GOOD;
        case OPT_PREVIEW:
            h->preview = 0;
            return SANE_STATUS_GOOD;
        default:
            return SANE_STATUS_UNSUPPORTED;
        }
    }

    if (action == SANE_ACTION_GET_VALUE) {
        switch (option) {
        case OPT_NUM_OPTS:
            *(SANE_Int *)value = NUM_OPTIONS;
            return SANE_STATUS_GOOD;
        case OPT_MODE:
            strcpy((char *)value, mode_list[h->mode]);
            return SANE_STATUS_GOOD;
        case OPT_RESOLUTION:
            *(SANE_Int *)value = h->resolution;
            return SANE_STATUS_GOOD;
        case OPT_SOURCE:
            strcpy((char *)value, source_list[h->source]);
            return SANE_STATUS_GOOD;
        case OPT_BRIGHTNESS:
            *(SANE_Int *)value = h->brightness;
            return SANE_STATUS_GOOD;
        case OPT_CONTRAST:
            *(SANE_Int *)value = h->contrast;
            return SANE_STATUS_GOOD;
        case OPT_TL_X:
            *(SANE_Fixed *)value = h->tl_x;
            return SANE_STATUS_GOOD;
        case OPT_TL_Y:
            *(SANE_Fixed *)value = h->tl_y;
            return SANE_STATUS_GOOD;
        case OPT_BR_X:
            *(SANE_Fixed *)value = h->br_x;
            return SANE_STATUS_GOOD;
        case OPT_BR_Y:
            *(SANE_Fixed *)value = h->br_y;
            return SANE_STATUS_GOOD;
        case OPT_PREVIEW:
            *(SANE_Bool *)value = h->preview ? SANE_TRUE : SANE_FALSE;
            return SANE_STATUS_GOOD;
        default:
            return SANE_STATUS_INVAL;
        }
    }

    if (action != SANE_ACTION_SET_VALUE) {
        return SANE_STATUS_INVAL;
    }

    switch (option) {
    case OPT_MODE:
        if (set_string_option(&h->mode, mode_list, (const char *)value, info)
            == SANE_STATUS_GOOD) {
            reset_page_state(h);
            return SANE_STATUS_GOOD;
        }
        return SANE_STATUS_INVAL;

    case OPT_SOURCE:
        if (strcmp((const char *)value, source_list[1]) == 0 && !h->has_adf) {
            return SANE_STATUS_INVAL;
        }
        if (set_string_option(&h->source, source_list, (const char *)value,
                              info) == SANE_STATUS_GOOD) {
            reset_page_state(h);
            return SANE_STATUS_GOOD;
        }
        return SANE_STATUS_INVAL;

    case OPT_RESOLUTION: {
        SANE_Int v = *(SANE_Int *)value;
        for (size_t i = 1; i <= (size_t)resolution_list[0]; ++i) {
            if (v == resolution_list[i]) {
                if (h->resolution != v) {
                    h->resolution = v;
                    reset_page_state(h);
                    if (info) {
                        *info |= SANE_INFO_RELOAD_PARAMS;
                    }
                }
                return SANE_STATUS_GOOD;
            }
        }
        return SANE_STATUS_INVAL;
    }

    case OPT_BRIGHTNESS: {
        SANE_Int v = *(SANE_Int *)value;
        if (v < brightness_range.min) {
            v = brightness_range.min;
            if (info) *info |= SANE_INFO_INEXACT;
        }
        if (v > brightness_range.max) {
            v = brightness_range.max;
            if (info) *info |= SANE_INFO_INEXACT;
        }
        if (h->brightness != v) {
            h->brightness = v;
            reset_page_state(h);
        }
        *(SANE_Int *)value = v;
        return SANE_STATUS_GOOD;
    }

    case OPT_CONTRAST: {
        SANE_Int v = *(SANE_Int *)value;
        if (v < contrast_range.min) {
            v = contrast_range.min;
            if (info) *info |= SANE_INFO_INEXACT;
        }
        if (v > contrast_range.max) {
            v = contrast_range.max;
            if (info) *info |= SANE_INFO_INEXACT;
        }
        if (h->contrast != v) {
            h->contrast = v;
            reset_page_state(h);
        }
        *(SANE_Int *)value = v;
        return SANE_STATUS_GOOD;
    }

    case OPT_TL_X:
    case OPT_TL_Y:
    case OPT_BR_X:
    case OPT_BR_Y: {
        const SANE_Range *r = NULL;
        SANE_Fixed *slot = NULL;
        switch (option) {
        case OPT_TL_X: r = &tl_x_range; slot = &h->tl_x; break;
        case OPT_TL_Y: r = &tl_y_range; slot = &h->tl_y; break;
        case OPT_BR_X: r = &br_x_range; slot = &h->br_x; break;
        default:       r = &br_y_range; slot = &h->br_y; break;
        }
        SANE_Fixed v = *(SANE_Fixed *)value;
        if (v < r->min) {
            v = r->min;
            if (info) *info |= SANE_INFO_INEXACT;
        }
        if (v > r->max) {
            v = r->max;
            if (info) *info |= SANE_INFO_INEXACT;
        }
        SANE_Fixed old = *slot;
        *slot = v;
        /* Keep the rectangle non-degenerate. */
        if (h->br_x <= h->tl_x || h->br_y <= h->tl_y) {
            *slot = old;
            return SANE_STATUS_INVAL;
        }
        *(SANE_Fixed *)value = v;
        reset_page_state(h);
        if (info) {
            *info |= SANE_INFO_RELOAD_PARAMS;
        }
        return SANE_STATUS_GOOD;
    }

    case OPT_PREVIEW:
        h->preview = (*(SANE_Bool *)value != 0) ? 1 : 0;
        return SANE_STATUS_GOOD;

    default:
        return SANE_STATUS_INVAL;
    }
}

SANE_Status sane_km1590mf_get_parameters(SANE_Handle handle,
                                         SANE_Parameters *params) {
    km_handle *h = handle;
    if (!h || !params) {
        return SANE_STATUS_INVAL;
    }

    compute_dimensions(h);

    memset(params, 0, sizeof(*params));
    params->last_frame = SANE_TRUE;
    params->pixels_per_line = (SANE_Int)h->width_px;
    params->lines = (SANE_Int)h->height_px;

    switch (current_km_mode(h)) {
    case KM_MODE_COLOR:
        params->format = SANE_FRAME_RGB;
        params->depth = 8;
        params->bytes_per_line = (SANE_Int)(h->width_px * 3);
        break;
    case KM_MODE_GRAY:
        params->format = SANE_FRAME_GRAY;
        params->depth = 8;
        params->bytes_per_line = (SANE_Int)h->width_px;
        break;
    default:
        params->format = SANE_FRAME_GRAY;
        params->depth = 1;
        params->bytes_per_line = (SANE_Int)((h->width_px + 7) / 8);
        break;
    }
    return SANE_STATUS_GOOD;
}

/* After a scan or next-page command has been issued, decide whether the feeder
 * really holds a page.  A queued sheet starts streaming data records; an empty
 * feeder answers immediately with a bare status (0x80 or 0xC2).  Any data that
 * arrives stays buffered in h->rx for fill_output().  Returns 1 if a page is
 * available, 0 if the feeder is empty, or -1 on a USB error.
 *
 * Note: the \x1bD "document check" command is deliberately not used.  On the
 * pagepro 1590MF it reports 0xC2 even with paper loaded and leaves the scanner
 * unable to start the following scan. */
static int adf_page_pending(km_handle *h, int timeout_ms) {
    uint8_t tmp[4096];
    int elapsed = 0;

    while (elapsed < timeout_ms) {
        const uint8_t *payload = NULL;
        size_t plen = 0, rlen = 0;
        uint8_t rtype = 0;
        int r = km_parse_record(&h->rx, &payload, &plen, &rlen, &rtype);

        if (r == KM_REC_DATA) {
            return 1;
        }
        if (r == KM_REC_END_PAGE || r == KM_REC_NO_DOC) {
            return 0;
        }
        if (r == KM_REC_ERROR) {
            return -1;
        }
        if (r == KM_REC_SKIP || r == KM_REC_NEXT_PAGE) {
            /* NEXT_PAGE marks the previous page's end; keep waiting for the
             * next page's first data record. */
            continue;
        }

        /* KM_REC_NEED_MORE: pull more bytes. */
        int transferred = 0;
        int rc = km_read(h, tmp, sizeof(tmp), 250);
        if (rc == KM_IO_TIMEOUT) {
            elapsed += 250;
            continue;
        }
        if (rc == KM_IO_CANCELLED) {
            return -1;
        }
        if (rc < 0) {
            DBG(1, "ADF probe read failed");
            return -1;
        }
        transferred = rc;
        if (transferred > 0) {
            if (km_buf_append(&h->rx, tmp, (size_t)transferred) < 0) {
                return -1;
            }
        } else {
            usleep(2000);
        }
    }

    /* Nothing arrived in time: assume the sheet is still warming up. */
    return 1;
}

SANE_Status sane_km1590mf_start(SANE_Handle handle) {
    km_handle *h = handle;
    if (!h) {
        return SANE_STATUS_INVAL;
    }

    km_source source = current_km_source(h);
    int continuing_adf = (h->page > 0 && source == KM_SOURCE_ADF);

    /* Reset per-page state. When continuing an ADF job, keep any bytes the
     * device already pipelined for the next page. */
    h->eof = 0;
    h->out_len = 0;
    h->out_pos = 0;
    h->jpeg_len = 0;
    h->lines_out = 0;
    h->timeouts = 0;
    if (!continuing_adf) {
        km_buf_consume(&h->rx, h->rx.len);
    }

    compute_dimensions(h);

    km_scan_params p;
    p.resolution = h->resolution;
    p.mode = current_km_mode(h);
    p.source = source;
    p.brightness = h->brightness / 2;
    p.contrast = h->contrast / 2;
    p.left = (int)mm_to_dots(SANE_UNFIX(h->tl_x), h->resolution);
    p.top = (int)mm_to_dots(SANE_UNFIX(h->tl_y), h->resolution);
    p.right = (int)mm_to_dots(SANE_UNFIX(h->br_x), h->resolution);
    p.bottom = (int)mm_to_dots(SANE_UNFIX(h->br_y), h->resolution);

    uint8_t cmd[256];
    size_t n;

    if (h->page == 0) {
        /* First page of the job: select the paper source and discard its
         * single-byte acknowledgement (0x80). */
        n = km_build_source_command(p.source, cmd, sizeof(cmd));
        if (n == 0) {
            return SANE_STATUS_INVAL;
        }
        SANE_Status st = write_command(h, cmd, n);
        if (st != SANE_STATUS_GOOD) {
            return st;
        }
        if (wait_status_byte(h, 3000) >= 0) {
            km_buf_consume(&h->rx, 1);
        }
    }

    if (continuing_adf) {
        /* Ask the feeder for the next sheet.  Whether one is actually present
         * is discovered from the response below, not from a pre-check. */
        n = km_build_next_page_command(cmd, sizeof(cmd));
    } else {
        n = km_build_scan_command(&p, cmd, sizeof(cmd));
    }
    if (n == 0) {
        return SANE_STATUS_INVAL;
    }

    DBG(2, "start: %s %ddpi %s area %d,%d-%d,%d", h->model, p.resolution,
        p.mode == KM_MODE_COLOR ? "color" :
        (p.mode == KM_MODE_GRAY ? "gray" : "lineart"),
        p.left, p.top, p.right, p.bottom);

    SANE_Status st = write_command(h, cmd, n);
    if (st != SANE_STATUS_GOOD) {
        return st;
    }

    if (p.source == KM_SOURCE_ADF) {
        int pending = adf_page_pending(h, 1500);
        if (pending == 0) {
            DBG(1, "ADF is empty");
            return SANE_STATUS_NO_DOCS;
        }
        if (pending < 0) {
            return SANE_STATUS_IO_ERROR;
        }
    }

    ++h->page;
    h->started = 1;
    return SANE_STATUS_GOOD;
}

SANE_Status sane_km1590mf_read(SANE_Handle handle, SANE_Byte *data,
                               SANE_Int max_length, SANE_Int *length) {
    km_handle *h = handle;
    if (!h || !data || !length) {
        return SANE_STATUS_INVAL;
    }
    *length = 0;

    if (!h->started) {
        return SANE_STATUS_INVAL;
    }

    for (;;) {
        if (h->out_pos < h->out_len) {
            size_t n = h->out_len - h->out_pos;
            if (n > (size_t)max_length) {
                n = (size_t)max_length;
            }
            memcpy(data, h->out + h->out_pos, n);
            h->out_pos += n;
            *length = (SANE_Int)n;
            if (h->out_pos == h->out_len) {
                h->out_pos = 0;
                h->out_len = 0;
            }
            return SANE_STATUS_GOOD;
        }
        if (h->eof) {
            return SANE_STATUS_EOF;
        }
        SANE_Status st = fill_output(h);
        if (st != SANE_STATUS_GOOD) {
            return st;
        }
    }
}

void sane_km1590mf_cancel(SANE_Handle handle) {
    km_handle *h = handle;
    if (!h) {
        return;
    }
    h->eof = 1;
    h->out_len = 0;
    h->out_pos = 0;
    h->jpeg_len = 0;
    km_buf_consume(&h->rx, h->rx.len);
    reset_page_state(h);
}

SANE_Status sane_km1590mf_set_io_mode(SANE_Handle handle,
                                      SANE_Bool non_blocking) {
    (void)handle;
    return non_blocking ? SANE_STATUS_UNSUPPORTED : SANE_STATUS_GOOD;
}

SANE_Status sane_km1590mf_get_select_fd(SANE_Handle handle, SANE_Int *fd) {
    (void)handle;
    (void)fd;
    return SANE_STATUS_UNSUPPORTED;
}
