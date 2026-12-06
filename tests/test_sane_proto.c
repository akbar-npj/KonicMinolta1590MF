// Unit tests for the hardware-independent scanner protocol helpers.
//
// Copyright 2026 the KonicMinolta1590MF contributors
// GPL-2.0-or-later

#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <assert.h>

#include "km1590mf_proto.h"

static void test_lineart_command(void) {
    km_scan_params p;
    memset(&p, 0, sizeof(p));
    p.resolution = 300;
    p.mode = KM_MODE_LINEART;
    p.source = KM_SOURCE_FLATBED;
    p.brightness = 0;
    p.contrast = 0;
    p.left = 0;
    p.top = 0;
    p.right = 2481;
    p.bottom = 3508;

    uint8_t buf[256];
    size_t n = km_build_scan_command(&p, buf, sizeof(buf));
    assert(n > 0);
    buf[n] = '\0';

    const char *expected =
        "\x1bX\n"
        "R=300,300\n"
        "M=TEXT\n"
        "C=RLENGTH\n"
        "B=0\n"
        "N=0\n"
        "U=OFF\n"
        "P=OFF\n"
        "A=0,0,2481,3508\n"
        "D=SIN\n"
        "\x80";

    if (n != strlen(expected) || memcmp(buf, expected, n) != 0) {
        fprintf(stderr, "lineart command mismatch:\n got: %s\n", (char *)buf);
        assert(0);
    }
    printf("  lineart/flatbed command OK\n");
}

static void test_color_adf_command(void) {
    km_scan_params p;
    memset(&p, 0, sizeof(p));
    p.resolution = 600;
    p.mode = KM_MODE_COLOR;
    p.source = KM_SOURCE_ADF;
    p.brightness = 10;
    p.contrast = -5;
    p.left = 0;
    p.top = 0;
    p.right = 4961;
    p.bottom = 7016;

    uint8_t buf[256];
    size_t n = km_build_scan_command(&p, buf, sizeof(buf));
    assert(n > 0);
    buf[n] = '\0';
    char *s = (char *)buf;

    assert(strstr(s, "R=600,600\n"));
    assert(strstr(s, "M=CGRAY\n"));
    assert(strstr(s, "C=JPEG\n"));
    assert(strstr(s, "B=+10\n"));
    assert(strstr(s, "N=-5\n"));
    /* D= selects simplex/duplex, not the paper source. */
    assert(strstr(s, "D=SIN\n"));
    assert(buf[n - 1] == 0x80);
    printf("  color command OK\n");
}

static void test_source_commands(void) {
    uint8_t buf[32];

    size_t n = km_build_source_command(KM_SOURCE_FLATBED, buf, sizeof(buf));
    const uint8_t fb[] = { 0x1b, 'S', '\n', 'F', 'B', '\n', 0x80 };
    assert(n == sizeof(fb));
    assert(memcmp(buf, fb, n) == 0);

    n = km_build_source_command(KM_SOURCE_ADF, buf, sizeof(buf));
    const uint8_t adf[] = { 0x1b, 'S', '\n', 'A', 'D', 'F', '\n', 0x80 };
    assert(n == sizeof(adf));
    assert(memcmp(buf, adf, n) == 0);

    printf("  source-selection commands OK\n");
}

static void test_next_page_command(void) {
    uint8_t buf[8];
    size_t n = km_build_next_page_command(buf, sizeof(buf));
    const uint8_t expected[] = { 0x1b, 'X', '\n', 0x80 };
    assert(n == sizeof(expected));
    assert(memcmp(buf, expected, n) == 0);
    printf("  next-page command OK\n");
}

static void test_packbits(void) {
    uint8_t out[512];

    /* Literal run: 0x03 -> four literal bytes. */
    const uint8_t lit[] = { 0x03, 0x10, 0x20, 0x30, 0x40 };
    memset(out, 0xAA, sizeof(out));
    size_t n = km_packbits_decode(lit, sizeof(lit), out, sizeof(out));
    assert(n == 4);
    assert(out[0] == 0x10 && out[1] == 0x20 && out[2] == 0x30 && out[3] == 0x40);

    /* Repeat run: 0x81 -> 128 copies of 0xFF, then a 3-byte literal. */
    const uint8_t rep[] = { 0x81, 0xFF, 0x02, 0x01, 0x02, 0x03 };
    memset(out, 0, sizeof(out));
    n = km_packbits_decode(rep, sizeof(rep), out, sizeof(out));
    assert(n == 131);
    for (int i = 0; i < 128; ++i) {
        assert(out[i] == 0xFF);
    }
    assert(out[128] == 0x01 && out[129] == 0x02 && out[130] == 0x03);

    /* 0x80 is a no-op. */
    const uint8_t noop[] = { 0x80, 0x00, 0x42 };
    memset(out, 0, sizeof(out));
    n = km_packbits_decode(noop, sizeof(noop), out, sizeof(out));
    assert(n == 1 && out[0] == 0x42);

    /* Truncated run must not overrun the output. */
    const uint8_t trunc[] = { 0x7F, 0x01 };
    memset(out, 0, sizeof(out));
    n = km_packbits_decode(trunc, sizeof(trunc), out, 8);
    assert(n == 1 && out[0] == 0x01);

    printf("  PackBits decode OK\n");
}

static void build_record(uint8_t *rec, size_t *len) {
    size_t i = 0;
    rec[i++] = 0x42; /* data header (< 0x80); low bits select mode/compression */
    rec[i++] = 0x0A; /* wrapper length = 10 */
    rec[i++] = 0x00;
    for (int k = 0; k < 10; ++k) {
        rec[i++] = (uint8_t)(0x40 + k);
    }
    rec[i++] = 0x03; /* payload length = 3 */
    rec[i++] = 0x00;
    rec[i++] = 'a';
    rec[i++] = 'b';
    rec[i++] = 'c';
    *len = i;
}

static void test_record_parser(void) {
    uint8_t rec[64];
    size_t rec_len = 0;
    build_record(rec, &rec_len);
    assert(rec_len == 18);

    km_buf b;
    km_buf_init(&b);

    /* Whole record at once. */
    assert(km_buf_append(&b, rec, rec_len) == 0);
    const uint8_t *payload = NULL;
    size_t plen = 0, rlen = 0;
    uint8_t rtype = 0;
    int r = km_parse_record(&b, &payload, &plen, &rlen, &rtype);
    assert(r == KM_REC_DATA);
    assert(rtype == 0x42);
    assert(plen == 3 && rlen == rec_len);
    assert(memcmp(payload, "abc", 3) == 0);
    km_buf_consume(&b, rlen);
    assert(b.len == 0);

    /* Split across two appends. */
    assert(km_buf_append(&b, rec, 10) == 0);
    r = km_parse_record(&b, &payload, &plen, &rlen, &rtype);
    assert(r == KM_REC_NEED_MORE);
    assert(km_buf_append(&b, rec + 10, rec_len - 10) == 0);
    r = km_parse_record(&b, &payload, &plen, &rlen, &rtype);
    assert(r == KM_REC_DATA);
    assert(memcmp(payload, "abc", 3) == 0);
    km_buf_consume(&b, rlen);

    /* Bare status bytes. */
    uint8_t end = 0x80;
    assert(km_buf_append(&b, &end, 1) == 0);
    assert(km_parse_record(&b, &payload, &plen, &rlen, &rtype) == KM_REC_END_PAGE);
    assert(b.len == 0);

    uint8_t next = 0x81;
    assert(km_buf_append(&b, &next, 1) == 0);
    assert(km_parse_record(&b, &payload, &plen, &rlen, &rtype) == KM_REC_NEXT_PAGE);
    assert(b.len == 0);

    /* 0x82 is the normal ADF end-of-page marker. */
    uint8_t page_end = 0x82;
    assert(km_buf_append(&b, &page_end, 1) == 0);
    assert(km_parse_record(&b, &payload, &plen, &rlen, &rtype) == KM_REC_END_PAGE);
    assert(b.len == 0);

    /* 0xC2 is the empty-feeder reply. */
    uint8_t nodoc = 0xC2;
    assert(km_buf_append(&b, &nodoc, 1) == 0);
    assert(km_parse_record(&b, &payload, &plen, &rlen, &rtype) == KM_REC_NO_DOC);
    assert(b.len == 0);

    /* Page-boundary status carrying the page descriptor record, as observed
     * at the end of every real ADF page: 82 03 00 <page:2 LE> 84. */
    const uint8_t trailer[] = { 0x82, 0x03, 0x00, 0x01, 0x00, 0x84, 0x80 };
    assert(km_buf_append(&b, trailer, sizeof(trailer)) == 0);
    assert(km_parse_record(&b, &payload, &plen, &rlen, &rtype) == KM_REC_END_PAGE);
    assert(b.len == 1); /* the trailing 0x80 remains */
    assert(km_parse_record(&b, &payload, &plen, &rlen, &rtype) == KM_REC_END_PAGE);
    assert(b.len == 0);

    /* The page counter in the descriptor increments; it must still be eaten. */
    const uint8_t trailer2[] = { 0x82, 0x03, 0x00, 0x02, 0x00, 0x84 };
    assert(km_buf_append(&b, trailer2, sizeof(trailer2)) == 0);
    assert(km_parse_record(&b, &payload, &plen, &rlen, &rtype) == KM_REC_END_PAGE);
    assert(b.len == 0);

    /* Unknown status byte (e.g. 0x83 cancel) is skipped. */
    uint8_t junk = 0x83;
    assert(km_buf_append(&b, &junk, 1) == 0);
    assert(km_parse_record(&b, &payload, &plen, &rlen, &rtype) == KM_REC_SKIP);
    assert(b.len == 0);

    /* A data header byte below 0x80 with a truncated record needs more. */
    uint8_t short_rec = 0x42;
    assert(km_buf_append(&b, &short_rec, 1) == 0);
    assert(km_parse_record(&b, &payload, &plen, &rlen, &rtype) == KM_REC_NEED_MORE);
    km_buf_consume(&b, b.len);

    km_buf_free(&b);
    printf("  record parser OK\n");
}

static void test_bytes_per_line(void) {
    assert(km_bytes_per_line(KM_MODE_LINEART, 2481) == 311);
    assert(km_bytes_per_line(KM_MODE_LINEART, 2480) == 310);
    assert(km_bytes_per_line(KM_MODE_GRAY, 2481) == 2481);
    assert(km_bytes_per_line(KM_MODE_COLOR, 2481) == 7443);
    printf("  bytes-per-line OK\n");
}

int main(void) {
    printf("Testing scanner protocol helpers...\n");
    test_lineart_command();
    test_color_adf_command();
    test_source_commands();
    test_next_page_command();
    test_packbits();
    test_record_parser();
    test_bytes_per_line();
    printf("ALL SANE PROTOCOL TESTS PASSED!\n");
    return 0;
}
