CC ?= cc
PKG_CONFIG ?= pkg-config

TARGET := usb-display-control
REPO_ROOT := $(abspath ../..)
LIBUSB_CFLAGS := $(shell $(PKG_CONFIG) --cflags libusb-1.0)
LIBUSB_LIBS := $(shell $(PKG_CONFIG) --libs libusb-1.0)

CFLAGS ?= -std=c11 -O2 -g -Wall -Wextra -Wpedantic
CFLAGS += -I$(REPO_ROOT)/protocol $(LIBUSB_CFLAGS)

.PHONY: all clean

all: $(TARGET)

$(TARGET): main.c $(REPO_ROOT)/protocol/display_protocol.h
	$(CC) $(CFLAGS) main.c $(LIBUSB_LIBS) -o $@

clean:
	rm -f $(TARGET)
