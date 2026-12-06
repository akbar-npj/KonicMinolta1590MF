// Full scan-path test: drives the real SANE backend against a scripted fake
// libusb device. Verifies command bytes, PackBits line decoding, JPEG color
// decoding, chunked sane_read() delivery and ADF-empty handling.
//
// Copyright 2026 the KonicMinolta1590MF contributors
// GPL-2.0-or-later

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <jpeglib.h>

#include "sane/sane.h"
#include "km1590mf_sane.h"

extern void fake_usb_set_script(const unsigned char *data, size_t len);
extern const unsigned char *fake_usb_last_command(size_t *len);

static unsigned char script[65536];
static size_t script_len = 0;

static void must(SANE_Status st, const char *what) {
    if (st != SANE_STATUS_GOOD) {
        fprintf(stderr, "FAIL: %s returned status %d\n", what, st);
        exit(1);
    }
}

static int find_option(SANE_Handle h, const char *name) {
    SANE_Int n = 0;
    must(sane_km1590mf_control_option(h, 0, SANE_ACTION_GET_VALUE, &n, NULL),
         "get num-options");
    for (SANE_Int i = 0; i < n; ++i) {
        const SANE_Option_Descriptor *d =
            sane_km1590mf_get_option_descriptor(h, i);
        if (d && d->name && strcmp(d->name, name) == 0) {
            return (int)i;
        }
    }
    fprintf(stderr, "FAIL: option '%s' not found\n", name);
    exit(1);
}

static void set_string(SANE_Handle h, const char *name, const char *value) {
    int opt = find_option(h, name);
    char buf[64];
    snprintf(buf, sizeof(buf), "%s", value);
    must(sane_km1590mf_control_option(h, opt, SANE_ACTION_SET_VALUE, buf, NULL),
         name);
}

static void set_int(SANE_Handle h, const char *name, SANE_Int value) {
    int opt = find_option(h, name);
    SANE_Int v = value;
    must(sane_km1590mf_control_option(h, opt, SANE_ACTION_SET_VALUE, &v, NULL),
         name);
}

static void set_fixed(SANE_Handle h, const char *name, SANE_Fixed value) {
    int opt = find_option(h, name);
    SANE_Fixed v = value;
    must(sane_km1590mf_control_option(h, opt, SANE_ACTION_SET_VALUE, &v, NULL),
         name);
}

static void set_small_area(SANE_Handle h, unsigned w, unsigned hgt,
                           int resolution) {
    set_fixed(h, "tl-x", 0);
    set_fixed(h, "tl-y", 0);
    set_fixed(h, "br-x", SANE_FIX((double)w * 25.4 / resolution));
    set_fixed(h, "br-y", SANE_FIX((double)hgt * 25.4 / resolution));
}

static void add_record(const unsigned char *payload, size_t n) {
    assert(script_len + n + 15 < sizeof(script));
    script[script_len++] = 0x42; /* data header (< 0x80) */
    script[script_len++] = 0x0A; /* wrapper length = 10 */
    script[script_len++] = 0x00;
    for (int i = 0; i < 10; ++i) {
        script[script_len++] = (unsigned char)(0x40 + i);
    }
    script[script_len++] = (unsigned char)(n & 0xff);
    script[script_len++] = (unsigned char)((n >> 8) & 0xff);
    memcpy(script + script_len, payload, n);
    script_len += n;
}

static size_t packbits_literal(const unsigned char *in, size_t n,
                               unsigned char *out) {
    size_t o = 0;
    size_t i = 0;
    while (i < n) {
        size_t chunk = n - i;
        if (chunk > 128) {
            chunk = 128;
        }
        out[o++] = (unsigned char)(chunk - 1);
        memcpy(out + o, in + i, chunk);
        o += chunk;
        i += chunk;
    }
    return o;
}

static SANE_Handle open_first_device(void) {
    SANE_Int version = 0;
    must(sane_km1590mf_init(&version, NULL), "init");

    const SANE_Device **list = NULL;
    must(sane_km1590mf_get_devices(&list, SANE_FALSE), "get_devices");
    if (!list || !list[0]) {
        fprintf(stderr, "FAIL: fake device not enumerated\n");
        exit(1);
    }

    /* The backend may also list configured network scanners; pick the fake
     * USB device explicitly. */
    const char *name = NULL;
    for (int i = 0; list[i]; ++i) {
        if (strncmp(list[i]->name, "libusb:", 7) == 0) {
            name = list[i]->name;
            break;
        }
    }
    if (!name) {
        fprintf(stderr, "FAIL: no USB fake device enumerated\n");
        exit(1);
    }

    SANE_Handle h = NULL;
    must(sane_km1590mf_open(name, &h), "open");
    return h;
}

static void test_mono_flatbed(void) {
    SANE_Handle h = open_first_device();

    set_string(h, "mode", "Lineart");
    set_int(h, "resolution", 300);
    set_small_area(h, 32, 8, 300);

    SANE_Parameters p;
    must(sane_km1590mf_get_parameters(h, &p), "get_parameters");
    assert(p.format == SANE_FRAME_GRAY);
    assert(p.depth == 1);
    assert(p.pixels_per_line == 32);
    assert(p.lines == 8);
    assert(p.bytes_per_line == 4);

    static const unsigned char lines[8][4] = {
        { 0xFF, 0x00, 0xAA, 0x55 },
        { 0xFF, 0x00, 0xAA, 0x55 },
        { 0x0F, 0xF0, 0x00, 0xFF },
        { 0x00, 0x00, 0x00, 0x00 },
        { 0x12, 0x34, 0x56, 0x78 },
        { 0x12, 0x34, 0x56, 0x78 },
        { 0x80, 0x01, 0x80, 0x01 },
        { 0xFF, 0xFF, 0xFF, 0xFF },
    };

    script_len = 0;
    script[script_len++] = 0x80; /* ack for the \x1bS source command */
    for (int i = 0; i < 8; ++i) {
        unsigned char packed[16];
        size_t n = packbits_literal(lines[i], 4, packed);
        add_record(packed, n);
    }
    script[script_len++] = 0x80;
    fake_usb_set_script(script, script_len);

    must(sane_km1590mf_start(h), "start");

    size_t cmdlen = 0;
    const unsigned char *cmd = fake_usb_last_command(&cmdlen);
    assert(cmdlen > 0 && cmd[cmdlen - 1] == 0x80);
    char cmdbuf[1024];
    assert(cmdlen < sizeof(cmdbuf));
    memcpy(cmdbuf, cmd, cmdlen);
    cmdbuf[cmdlen] = '\0';
    assert(strstr(cmdbuf, "R=300,300\n"));
    assert(strstr(cmdbuf, "M=TEXT\n"));
    assert(strstr(cmdbuf, "C=RLENGTH\n"));
    assert(strstr(cmdbuf, "A=0,0,32,8\n"));
    assert(strstr(cmdbuf, "D=SIN\n"));

    unsigned char out[64];
    size_t total = 0;
    for (;;) {
        SANE_Int len = 0;
        /* Deliberately small buffer to exercise partial reads. */
        SANE_Status st = sane_km1590mf_read(h, out + total, 3, &len);
        if (st == SANE_STATUS_EOF) {
            break;
        }
        must(st, "read");
        total += (size_t)len;
        assert(total <= sizeof(out));
    }
    assert(total == 32);
    /* Line-art bits pass through unchanged (1 = black). */
    assert(memcmp(out, lines, 32) == 0);

    sane_km1590mf_cancel(h);
    sane_km1590mf_close(h);
    sane_km1590mf_exit();
    printf("  mono flatbed scan OK (32 bytes, chunked reads)\n");
}

static void make_jpeg(unsigned char **out, unsigned long *out_len) {
    struct jpeg_compress_struct cinfo;
    struct jpeg_error_mgr jerr;

    memset(&cinfo, 0, sizeof(cinfo));
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_compress(&cinfo);
    jpeg_mem_dest(&cinfo, out, out_len);

    cinfo.image_width = 32;
    cinfo.image_height = 8;
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, 95, TRUE);
    jpeg_start_compress(&cinfo, TRUE);

    unsigned char row[32 * 3];
    for (int y = 0; y < 8; ++y) {
        for (int x = 0; x < 32; ++x) {
            row[x * 3 + 0] = (unsigned char)(x * 8);
            row[x * 3 + 1] = (unsigned char)(y * 30);
            row[x * 3 + 2] = 128;
        }
        JSAMPROW rp = row;
        jpeg_write_scanlines(&cinfo, &rp, 1);
    }

    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);
}

static void test_color_flatbed(void) {
    unsigned char *jpeg = NULL;
    unsigned long jpeg_len = 0;
    make_jpeg(&jpeg, &jpeg_len);
    assert(jpeg && jpeg_len > 0);

    SANE_Handle h = open_first_device();

    set_string(h, "mode", "Color");
    set_int(h, "resolution", 300);
    set_small_area(h, 32, 8, 300);

    SANE_Parameters p;
    must(sane_km1590mf_get_parameters(h, &p), "get_parameters");
    assert(p.format == SANE_FRAME_RGB);
    assert(p.depth == 8);
    assert(p.pixels_per_line == 32);
    assert(p.lines == 8);
    assert(p.bytes_per_line == 96);

    script_len = 0;
    script[script_len++] = 0x80; /* ack for the \x1bS source command */
    size_t pos = 0;
    while (pos < jpeg_len) {
        size_t n = jpeg_len - pos;
        if (n > 100) {
            n = 100;
        }
        add_record(jpeg + pos, n);
        pos += n;
    }
    script[script_len++] = 0x80;
    fake_usb_set_script(script, script_len);

    must(sane_km1590mf_start(h), "start");

    size_t cmdlen = 0;
    const unsigned char *cmd = fake_usb_last_command(&cmdlen);
    char cmdbuf[1024];
    assert(cmdlen < sizeof(cmdbuf));
    memcpy(cmdbuf, cmd, cmdlen);
    cmdbuf[cmdlen] = '\0';
    assert(strstr(cmdbuf, "M=CGRAY\n"));
    assert(strstr(cmdbuf, "C=JPEG\n"));

    unsigned char out[768];
    size_t total = 0;
    for (;;) {
        SANE_Int len = 0;
        SANE_Status st = sane_km1590mf_read(h, out + total,
                                            (SANE_Int)(sizeof(out) - total),
                                            &len);
        if (st == SANE_STATUS_EOF) {
            break;
        }
        must(st, "read");
        total += (size_t)len;
        assert(total <= sizeof(out));
    }
    assert(total == 768);

    /* JPEG is lossy, but the decoded image must not be blank. */
    int nonzero = 0;
    for (size_t i = 0; i < total; ++i) {
        if (out[i] != 0) {
            nonzero = 1;
            break;
        }
    }
    assert(nonzero);

    sane_km1590mf_cancel(h);
    sane_km1590mf_close(h);
    sane_km1590mf_exit();
    free(jpeg);
    printf("  color flatbed scan OK (768 bytes, JPEG decoded)\n");
}

static void test_adf_empty(void) {
    SANE_Handle h = open_first_device();
    set_string(h, "source", "ADF");

    /* Source-select ack (0x80) followed by the scan command's empty-feeder
     * reply (0x80 with no data records). */
    static const unsigned char replies[] = { 0x80, 0x80 };
    fake_usb_set_script(replies, sizeof(replies));

    SANE_Status st = sane_km1590mf_start(h);
    if (st != SANE_STATUS_NO_DOCS) {
        fprintf(stderr, "FAIL: ADF empty start returned %d, expected NO_DOCS\n",
                st);
        exit(1);
    }

    sane_km1590mf_close(h);
    sane_km1590mf_exit();
    printf("  ADF empty detected as NO_DOCS OK\n");
}

static void add_mono_page(const unsigned char lines[][4], int count,
                          unsigned char terminator) {
    for (int i = 0; i < count; ++i) {
        unsigned char packed[16];
        size_t n = packbits_literal(lines[i], 4, packed);
        add_record(packed, n);
    }
    script[script_len++] = terminator;
}

static size_t read_all(SANE_Handle h, unsigned char *out, size_t cap) {
    size_t total = 0;
    for (;;) {
        SANE_Int len = 0;
        SANE_Status st = sane_km1590mf_read(h, out + total,
                                            (SANE_Int)(cap - total), &len);
        if (st == SANE_STATUS_EOF) {
            break;
        }
        must(st, "read");
        total += (size_t)len;
        assert(total <= cap);
    }
    return total;
}

static void test_adf_multipage(void) {
    static const unsigned char page1[8][4] = {
        { 0x11, 0x11, 0x11, 0x11 },
        { 0x22, 0x22, 0x22, 0x22 },
        { 0x33, 0x33, 0x33, 0x33 },
        { 0x44, 0x44, 0x44, 0x44 },
        { 0x55, 0x55, 0x55, 0x55 },
        { 0x66, 0x66, 0x66, 0x66 },
        { 0x77, 0x77, 0x77, 0x77 },
        { 0x88, 0x88, 0x88, 0x88 },
    };
    static const unsigned char page2[8][4] = {
        { 0xA1, 0xA1, 0xA1, 0xA1 },
        { 0xB2, 0xB2, 0xB2, 0xB2 },
        { 0xC3, 0xC3, 0xC3, 0xC3 },
        { 0xD4, 0xD4, 0xD4, 0xD4 },
        { 0xE5, 0xE5, 0xE5, 0xE5 },
        { 0xF6, 0xF6, 0xF6, 0xF6 },
        { 0x17, 0x17, 0x17, 0x17 },
        { 0x28, 0x28, 0x28, 0x28 },
    };

    SANE_Handle h = open_first_device();
    set_string(h, "mode", "Lineart");
    set_int(h, "resolution", 300);
    set_small_area(h, 32, 8, 300);
    set_string(h, "source", "ADF");

    script_len = 0;
    script[script_len++] = 0x80; /* ack for \x1bS */
    add_mono_page(page1, 8, 0x82); /* normal ADF end-of-page */
    add_mono_page(page2, 8, 0x82);
    script[script_len++] = 0x80; /* empty feeder on the third request */
    fake_usb_set_script(script, script_len);

    /* Page 1: full scan command. */
    must(sane_km1590mf_start(h), "start page 1");
    size_t cmdlen = 0;
    const unsigned char *cmd = fake_usb_last_command(&cmdlen);
    assert(cmdlen > 4); /* not the short next-page command */

    unsigned char out[64];
    size_t total = read_all(h, out, sizeof(out));
    assert(total == 32);
    assert(memcmp(out, page1, 32) == 0);

    /* Page 2: must send the 4-byte next-page command and keep buffered data. */
    must(sane_km1590mf_start(h), "start page 2");
    cmd = fake_usb_last_command(&cmdlen);
    assert(cmdlen == 4);
    assert(cmd[0] == 0x1b && cmd[1] == 'X' && cmd[2] == '\n' && cmd[3] == 0x80);

    total = read_all(h, out, sizeof(out));
    assert(total == 32);
    assert(memcmp(out, page2, 32) == 0);

    /* Page 3: feeder is empty. */
    SANE_Status st = sane_km1590mf_start(h);
    assert(st == SANE_STATUS_NO_DOCS);

    sane_km1590mf_cancel(h);
    sane_km1590mf_close(h);
    sane_km1590mf_exit();
    printf("  ADF multi-page scan OK (2 pages, next-page command)\n");
}

int main(void) {
    printf("Testing SANE backend scan path with a fake USB device...\n");
    test_mono_flatbed();
    test_color_flatbed();
    test_adf_empty();
    test_adf_multipage();
    printf("ALL SANE SCAN-PATH TESTS PASSED!\n");
    return 0;
}
