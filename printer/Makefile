CXX ?= g++
CC ?= gcc
CXXFLAGS ?= -std=c++11 -O2 -Wall -Wextra
CFLAGS ?= -O2 -Wall -Wextra

# Include local cups_raster.h
INCLUDES = -Isrc

# Link with libcups. Prefer the runtime soname so the filter builds without
# libcups headers/dev symlinks, which are often absent on minimal ARM64 images.
LIB_CUPS := $(firstword $(wildcard \
    /usr/lib64/libcups.so.2 \
    /usr/lib/aarch64-linux-gnu/libcups.so.2 \
    /usr/lib/x86_64-linux-gnu/libcups.so.2 \
    /usr/lib/arm-linux-gnueabihf/libcups.so.2 \
    /usr/lib/riscv64-linux-gnu/libcups.so.2 \
    /usr/lib/libcups.so.2))
ifeq ($(LIB_CUPS),)
LIB_CUPS := -lcups
endif

# libpng + zlib for km1590mf-topdf.  For a cross build, override both, e.g.
#   make topdf PNG_CFLAGS="-I<staging>/usr/include" \
#             PNG_LIBS="-L<staging>/usr/lib -lpng16 -lz"
PNG_CFLAGS ?= $(shell pkg-config --cflags libpng 2>/dev/null)
PNG_LIBS ?= $(shell pkg-config --libs libpng zlib 2>/dev/null)
ifeq ($(PNG_LIBS),)
PNG_LIBS := -lpng -lz
endif

TARGET = rastertokm1590mf
SRCS = src/rastertokm1590mf.cc src/job.cc src/line.cc
OBJS = $(SRCS:.cc=.o)

TOPDF = km1590mf-topdf
BACKEND = km1590mf

all: $(TARGET) $(TOPDF) $(BACKEND)

$(TARGET): $(OBJS)
	$(CXX) $(CXXFLAGS) -o $@ $(OBJS) $(LIB_CUPS)

src/%.o: src/%.cc
	$(CXX) $(CXXFLAGS) $(INCLUDES) -c $< -o $@

# text/plain, image/jpeg, image/png -> application/pdf
$(TOPDF): src/km1590mf-topdf.c
	$(CC) $(CFLAGS) $(PNG_CFLAGS) -o $@ $< $(PNG_LIBS)

# km1590mf://host:port backend: forwards the job and turns PJL USTATUS into
# printer-state-reasons.  No CUPS headers or libraries needed.
$(BACKEND): backend/km1590mf.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f $(OBJS) $(TARGET) $(TOPDF) $(BACKEND)

.PHONY: all clean
