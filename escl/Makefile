# eSCL (AirScan) shim for the Konica Minolta pagepro 1590MF series.
#
# Deliberately dependency-free: the shim links against libc only, so the same
# source builds for a desktop and for an OpenWrt router without libusb,
# libjpeg, SANE or Avahi.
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
	$(CC) $(CFLAGS) -o $@ $(OBJ) $(LDFLAGS)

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
