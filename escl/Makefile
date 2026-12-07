# eSCL (AirScan) shim for the Konica Minolta pagepro 1590MF series.
#
# Dependency-free by default: the shim links against libc only, so the same
# source builds for a desktop and for an OpenWrt router without libusb,
# libjpeg, SANE or Avahi.
#
# If zlib is present it is used to compress 8-bit grayscale PDF pages with
# /FlateDecode; without it those pages fall back to RunLengthDecode.  Force a
# libc-only binary with: make ZLIB=0
#
#   make                 build ./escl_shim
#   make DEBUG=1         build with -g -O0 and sanitizers
#   make CC=<triplet>-gcc cross-compile
#   make install         install to $(DESTDIR)$(PREFIX)/bin

PREFIX ?= /usr/local
BINDIR  = $(PREFIX)/bin

CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra -std=c11
CPPFLAGS += -D_GNU_SOURCE
# The scanner runs in a worker thread so the HTTP side stays responsive while
# a sheet is being scanned.
LDLIBS  += -pthread
CFLAGS  += -pthread

# Optional zlib, auto-detected.  \043 is '#'; a literal one would start a
# make comment.
ifeq ($(ZLIB),)
ZLIB := $(shell printf '\043include <zlib.h>\nint main(void){return 0;}\n' | \
          $(CC) -x c - -lz -o /dev/null >/dev/null 2>&1 && echo 1 || echo 0)
endif
ifeq ($(ZLIB),1)
CPPFLAGS += -DESCL_HAVE_ZLIB
LDLIBS   += -lz
endif

ifeq ($(DEBUG),1)
CFLAGS += -g -O0 -fsanitize=address,undefined
endif

# The protocol builder/parser is shared with the SANE backend.  Compile it
# into a local object so a cross build never touches scanner/.
PROTO_SRC = ../scanner/km1590mf_proto.c

SRC = escl_shim.c km_net.c escl_pdf.c escl_mdns.c
OBJ = $(SRC:.c=.o) km1590mf_proto.o

all: escl_shim

escl_shim: $(OBJ)
	$(CC) $(CFLAGS) -o $@ $(OBJ) $(LDFLAGS) $(LDLIBS)

%.o: %.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c -o $@ $<

km1590mf_proto.o: $(PROTO_SRC)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c -o $@ $<

-include $(SRC:.c=.d) km1590mf_proto.d

install: escl_shim
	install -d $(DESTDIR)$(BINDIR)
	install -m 0755 escl_shim $(DESTDIR)$(BINDIR)/escl_shim

clean:
	rm -f $(OBJ) $(SRC:.c=.d) km1590mf_proto.d escl_shim

.PHONY: all install clean
