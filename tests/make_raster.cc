// Generates a synthetic 1-bit CUPS raster file plus the PBM image it should
// decode back to. Used by test_e2e.sh to verify the filter round-trips.
//
// Copyright 2026 the KonicMinolta1590MF contributors
// GPL-2.0-or-later

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <vector>
#include <cstdint>

#include "cups_raster.h"

namespace {

const unsigned kWidth = 512;   // multiple of 8 so PBM width matches exactly
const unsigned kHeight = 96;
const unsigned kBytesPerLine = kWidth / 8;

void fill_rows(std::vector<std::vector<uint8_t>> &rows) {
    rows.assign(kHeight, std::vector<uint8_t>(kBytesPerLine, 0));

    // 0-9: blank (exercises the 0xFF zero-line encoding)
    // 10-19: solid black (exercises repeat runs)
    for (unsigned y = 10; y < 20; ++y) {
        memset(rows[y].data(), 0xFF, kBytesPerLine);
    }

    // 20-39: gradient-ish blocks (exercises substitutes)
    for (unsigned y = 20; y < 40; ++y) {
        for (unsigned x = 0; x < kBytesPerLine; ++x) {
            rows[y][x] = static_cast<uint8_t>((x * 7 + y * 13) & 0xFF);
        }
    }

    // 40-49: identical to row 39 (exercises zero-edit delta lines)
    for (unsigned y = 40; y < 50; ++y) {
        rows[y] = rows[39];
    }

    // 50-59: blank again
    // 60-95: alternating stripe patterns (mixed repeats and substitutes)
    for (unsigned y = 60; y < kHeight; ++y) {
        for (unsigned x = 0; x < kBytesPerLine; ++x) {
            rows[y][x] = static_cast<uint8_t>((x + y) % 3 == 0 ? 0xAA : 0x00);
        }
    }
}

bool write_raster(const char *path,
                  const std::vector<std::vector<uint8_t>> &rows,
                  unsigned dpi,
                  bool duplex,
                  const char *mediatype,
                  unsigned mediaposition,
                  const char *papersize) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        perror("open raster");
        return false;
    }

    cups_raster_t *ras = cupsRasterOpen(fd, CUPS_RASTER_WRITE);
    if (!ras) {
        fprintf(stderr, "cupsRasterOpen(write) failed\n");
        close(fd);
        return false;
    }

    cups_page_header2_t h;
    memset(&h, 0, sizeof(h));
    h.cupsWidth = kWidth;
    h.cupsHeight = kHeight;
    h.HWResolution[0] = dpi;
    h.HWResolution[1] = dpi;
    h.cupsBitsPerColor = 1;
    h.cupsBitsPerPixel = 1;
    h.cupsNumColors = 1;
    h.cupsBytesPerLine = kBytesPerLine;
    h.cupsColorSpace = CUPS_CSPACE_K;
    h.cupsColorOrder = CUPS_ORDER_CHUNKED;
    h.NumCopies = 1;
    h.Duplex = duplex ? CUPS_TRUE : CUPS_FALSE;
    h.MediaPosition = mediaposition;
    h.PageSize[0] = 595;
    h.PageSize[1] = 842;
    strncpy(h.cupsPageSizeName, papersize, sizeof(h.cupsPageSizeName) - 1);
    strncpy(h.MediaType, mediatype, sizeof(h.MediaType) - 1);

    if (!cupsRasterWriteHeader2(ras, &h)) {
        fprintf(stderr, "cupsRasterWriteHeader2 failed\n");
        cupsRasterClose(ras);
        close(fd);
        return false;
    }
    for (auto &row : rows) {
        if (!cupsRasterWritePixels(ras, const_cast<unsigned char *>(row.data()),
                                   static_cast<unsigned>(row.size()))) {
            fprintf(stderr, "cupsRasterWritePixels failed\n");
            cupsRasterClose(ras);
            close(fd);
            return false;
        }
    }

    cupsRasterClose(ras);
    close(fd);
    return true;
}

bool write_pbm(const char *path, const std::vector<std::vector<uint8_t>> &rows) {
    FILE *f = fopen(path, "wb");
    if (!f) {
        perror("open pbm");
        return false;
    }
    fprintf(f, "P4 %u %u\n", kWidth, kHeight);
    for (auto &row : rows) {
        fwrite(row.data(), 1, row.size(), f);
    }
    fclose(f);
    return true;
}

} // namespace

int main(int argc, char *argv[]) {
    if (argc != 3 && argc != 8) {
        fprintf(stderr,
                "usage: %s <raster-out> <pbm-out> [dpi duplex mediatype position papersize]\n",
                argv[0]);
        return 1;
    }

    unsigned dpi = 600;
    bool duplex = false;
    const char *mediatype = "PLAIN";
    unsigned mediaposition = 0;
    const char *papersize = "A4";
    if (argc == 8) {
        dpi = static_cast<unsigned>(atoi(argv[3]));
        duplex = atoi(argv[4]) != 0;
        mediatype = argv[5];
        mediaposition = static_cast<unsigned>(atoi(argv[6]));
        papersize = argv[7];
    }

    std::vector<std::vector<uint8_t>> rows;
    fill_rows(rows);

    if (!write_raster(argv[1], rows, dpi, duplex, mediatype, mediaposition, papersize)) {
        return 1;
    }
    if (!write_pbm(argv[2], rows)) {
        return 1;
    }
    return 0;
}
