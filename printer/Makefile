CXX ?= g++
CXXFLAGS ?= -std=c++11 -O2 -Wall -Wextra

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

TARGET = rastertokm1590mf
SRCS = src/rastertokm1590mf.cc src/job.cc src/line.cc
OBJS = $(SRCS:.cc=.o)

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CXX) $(CXXFLAGS) -o $@ $(OBJS) $(LIB_CUPS)

src/%.o: src/%.cc
	$(CXX) $(CXXFLAGS) $(INCLUDES) -c $< -o $@

clean:
	rm -f $(OBJS) $(TARGET)

.PHONY: all clean
