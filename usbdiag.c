// usbdiag - diagnose capture-mode USB transfers on the JMS583 (BOT alt 0 vs UAS alt 1)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <libusb.h>

#define VID 0x152d
#define PID 0x0583

static uint8_t ctrl_get_interface(libusb_device_handle *h)
{
    uint8_t alt = 0xff;
    int r = libusb_control_transfer(h, 0x81, 0x0A, 0, 0, &alt, 1, 2000);
    printf("  GET_INTERFACE -> r=%d alt=%d\n", r, alt);
    return alt;
}

static void dump_hex(const char *tag, const uint8_t *p, int n)
{
    printf("  %s (%d):", tag, n);
    for (int i = 0; i < n && i < 48; i++) printf(" %02x", p[i]);
    printf("\n");
}

int main(int argc, char **argv)
{
    int verbose = (argc > 1 && !strcmp(argv[1], "-v"));
    libusb_context *ctx = NULL;
    libusb_init(&ctx);
    libusb_set_option(ctx, LIBUSB_OPTION_LOG_LEVEL,
                      verbose ? LIBUSB_LOG_LEVEL_DEBUG : LIBUSB_LOG_LEVEL_WARNING);

    libusb_device **list = NULL;
    ssize_t n = libusb_get_device_list(ctx, &list);
    libusb_device *dev = NULL;
    for (ssize_t i = 0; i < n; i++) {
        struct libusb_device_descriptor dd;
        libusb_get_device_descriptor(list[i], &dd);
        if (dd.idVendor == VID && dd.idProduct == PID) { dev = list[i]; break; }
    }
    if (!dev) { fprintf(stderr, "not found\n"); return 1; }

    if (argc > 1 && !strcmp(argv[1], "reattach")) {
        // Ask the kernel to re-enumerate the device so normal drivers re-bind.
        libusb_device_handle *rh = NULL;
        int rr = libusb_open(dev, &rh);
        printf("reattach: open=%d kernel_driver_active=%d\n", rr, rr == 0 ? libusb_kernel_driver_active(rh, 0) : -1);
        if (rr == 0) {
            rr = libusb_reset_device(rh);
            printf("reattach: reset_device=%d (%s)\n", rr, libusb_error_name(rr));
            libusb_close(rh);
        }
        libusb_free_device_list(list, 1);
        libusb_exit(ctx);
        return 0;
    }

    libusb_device_handle *h = NULL;
    int r = libusb_open(dev, &h);
    printf("open=%d\n", r);
    printf("kernel_driver_active=%d\n", libusb_kernel_driver_active(h, 0));
    r = libusb_detach_kernel_driver(h, 0);
    printf("detach=%d (%s)\n", r, libusb_error_name(r));
    r = libusb_claim_interface(h, 0);
    printf("claim=%d (%s)\n", r, libusb_error_name(r));
    printf("after claim alt:"); ctrl_get_interface(h);

    // explicitly cycle alt settings via libusb so its endpoint tables rebuild
    r = libusb_set_interface_alt_setting(h, 0, 1);
    printf("set_alt(1)=%d (%s)\n", r, libusb_error_name(r));
    printf("after set_alt(1):"); ctrl_get_interface(h);
    r = libusb_set_interface_alt_setting(h, 0, 0);
    printf("set_alt(0)=%d (%s)\n", r, libusb_error_name(r));
    printf("after set_alt(0):"); ctrl_get_interface(h);

    // BOT smoke: CBW INQUIRY on ep 0x02
    uint8_t cbw[31];
    memset(cbw, 0, sizeof cbw);
    uint32_t sig = 0x43425355, tag = 0x11223344, dlen = 36;
    memcpy(cbw, &sig, 4); memcpy(cbw + 4, &tag, 4); memcpy(cbw + 8, &dlen, 4);
    cbw[12] = 0x80; cbw[13] = 0; cbw[14] = 6; cbw[15] = 0x12; cbw[19] = 36;
    int xfer = 0;
    r = libusb_bulk_transfer(h, 0x02, cbw, 31, &xfer, 3000);
    printf("BOT bulk OUT(0x02) CBW: r=%d (%s) xfer=%d\n", r, libusb_error_name(r), xfer);
    if (r == 0) {
        uint8_t buf[64];
        memset(buf, 0, sizeof buf);
        r = libusb_bulk_transfer(h, 0x81, buf, 36, &xfer, 3000);
        printf("BOT bulk IN(0x81) data: r=%d (%s) xfer=%d\n", r, libusb_error_name(r), xfer);
        if (r == 0 && xfer >= 36) dump_hex("INQUIRY", buf, 36);
        memset(buf, 0, sizeof buf);
        r = libusb_bulk_transfer(h, 0x81, buf, 13, &xfer, 3000);
        printf("BOT bulk IN(0x81) CSW: r=%d (%s) xfer=%d\n", r, libusb_error_name(r), xfer);
        if (r == 0) dump_hex("CSW", buf, 13);
    }

    // Now switch back to UAS alt 1 (via libusb so endpoint tables update) and test a UAS Command IU INQUIRY
    r = libusb_set_interface_alt_setting(h, 0, 1);
    printf("set_alt(1)=%d (%s)\n", r, libusb_error_name(r));
    printf("after set_alt(1):"); ctrl_get_interface(h);

    uint8_t ciu[32];
    memset(ciu, 0, sizeof ciu);
    ciu[0] = 0x01;          // IU id COMMAND
    ciu[2] = 0x21;          // tag
    ciu[4] = 0x00;          // lun
    ciu[6] = 0x00; ciu[7] = 0x06; // CDB length 6
    ciu[8] = 0x12;          // INQUIRY
    ciu[12] = 36;           // allocation length
    r = libusb_bulk_transfer(h, 0x01, ciu, 32, &xfer, 3000);
    printf("UAS cmd IU OUT(0x01): r=%d (%s) xfer=%d\n", r, libusb_error_name(r), xfer);
    if (r == 0) {
        uint8_t buf[128];
        memset(buf, 0, sizeof buf);
        r = libusb_bulk_transfer(h, 0x82, buf, 16 + 36, &xfer, 3000);
        printf("UAS IN(0x82): r=%d (%s) xfer=%d\n", r, libusb_error_name(r), xfer);
        if (r == 0) dump_hex("0x82", buf, xfer);
        memset(buf, 0, sizeof buf);
        r = libusb_bulk_transfer(h, 0x83, buf, 64, &xfer, 3000);
        printf("UAS IN(0x83): r=%d (%s) xfer=%d\n", r, libusb_error_name(r), xfer);
        if (r == 0) dump_hex("0x83", buf, xfer);
    }

    libusb_release_interface(h, 0);
    libusb_close(h);
    libusb_free_device_list(list, 1);
    libusb_exit(ctx);
    return 0;
}
