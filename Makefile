CC      ?= clang
CFLAGS  ?= -O2 -Wall
USB_CFLAGS := $(shell pkg-config --cflags libusb-1.0)
USB_LIBS   := $(shell pkg-config --libs libusb-1.0)
FW         := -framework IOKit -framework CoreFoundation

all: usbsmart usbdiag

usbsmart: usbsmart.c
	$(CC) $(CFLAGS) $(USB_CFLAGS) -o $@ $< $(USB_LIBS) $(FW)

usbdiag: usbdiag.c
	$(CC) $(CFLAGS) $(USB_CFLAGS) -o $@ $< $(USB_LIBS)

clean:
	rm -f usbsmart usbdiag
.PHONY: all clean
