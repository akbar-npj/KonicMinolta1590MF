# Build the out-of-tree SANE backend.
#
# Produces libsane-km1590mf.so.1.0.0 plus the .so.1 and .so symlinks that the
# SANE dll loader expects.

CC ?= cc
CFLAGS ?= -O2 -g -fPIC -Wall -Wextra
CPPFLAGS += -I. -Isane

LIBUSB_CFLAGS := $(shell pkg-config --cflags libusb-1.0 2>/dev/null)
LIBUSB_LIBS := $(shell pkg-config --libs libusb-1.0 2>/dev/null)
ifeq ($(strip $(LIBUSB_CFLAGS)),)
LIBUSB_CFLAGS := -I/usr/include/libusb-1.0
endif
ifeq ($(strip $(LIBUSB_LIBS)),)
LIBUSB_LIBS := -lusb-1.0
endif
CPPFLAGS += $(LIBUSB_CFLAGS)
LDLIBS += $(LIBUSB_LIBS) -ljpeg

SONAME := libsane-km1590mf.so.1
REALNAME := libsane-km1590mf.so.1.0.0
OBJS := km1590mf.o km1590mf_proto.o

all: $(REALNAME)

$(REALNAME): $(OBJS)
	$(CC) -shared -Wl,-soname,$(SONAME) -o $@ $(OBJS) $(LDFLAGS) $(LDLIBS)
	ln -sf $(REALNAME) $(SONAME)
	ln -sf $(REALNAME) libsane-km1590mf.so

%.o: %.c km1590mf_proto.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(OBJS) $(REALNAME) $(SONAME) libsane-km1590mf.so

.PHONY: all clean
