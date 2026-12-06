// Minimal libusb-1.0 stand-in used by tests/test_sane_scan.c.
//
// Implements only the calls made by scanner/km1590mf.c and replays a scripted
// bulk-IN byte stream, so the whole SANE read path can be tested without a
// physical scanner.
//
// Copyright 2026 the KonicMinolta1590MF contributors
// GPL-2.0-or-later

#include <libusb.h>
#include <stdio.h>
#include <string.h>

static unsigned char dev_storage[64];
static unsigned char handle_storage[64];

#define FAKE_DEV ((libusb_device *)dev_storage)
#define FAKE_HANDLE ((libusb_device_handle *)handle_storage)

static const unsigned char *in_script = NULL;
static size_t in_script_len = 0;
static size_t in_script_pos = 0;

static unsigned char last_cmd[1024];
static size_t last_cmd_len = 0;

void fake_usb_set_script(const unsigned char *data, size_t len) {
    in_script = data;
    in_script_len = len;
    in_script_pos = 0;
}

const unsigned char *fake_usb_last_command(size_t *len) {
    *len = last_cmd_len;
    return last_cmd;
}

int libusb_init(libusb_context **ctx) {
    if (ctx) {
        *ctx = (libusb_context *)dev_storage;
    }
    return 0;
}

void libusb_exit(libusb_context *ctx) {
    (void)ctx;
}

const char *libusb_error_name(int error_code) {
    (void)error_code;
    return "fake-usb-error";
}

ssize_t libusb_get_device_list(libusb_context *ctx, libusb_device ***list) {
    (void)ctx;
    static libusb_device *devs[2];
    devs[0] = FAKE_DEV;
    devs[1] = NULL;
    *list = devs;
    return 1;
}

void libusb_free_device_list(libusb_device **list, int unref_devices) {
    (void)list;
    (void)unref_devices;
}

int libusb_get_device_descriptor(libusb_device *dev,
                                 struct libusb_device_descriptor *desc) {
    (void)dev;
    memset(desc, 0, sizeof(*desc));
    desc->bLength = 18;
    desc->bDescriptorType = LIBUSB_DT_DEVICE;
    desc->idVendor = 0x132b;
    desc->idProduct = 0x20ea; /* pagepro 1590MF */
    return 0;
}

uint8_t libusb_get_bus_number(libusb_device *dev) {
    (void)dev;
    return 1;
}

uint8_t libusb_get_device_address(libusb_device *dev) {
    (void)dev;
    return 4;
}

libusb_device *libusb_ref_device(libusb_device *dev) {
    return dev;
}

void libusb_unref_device(libusb_device *dev) {
    (void)dev;
}

static struct libusb_endpoint_descriptor endpoints[2] = {
    { .bLength = 7, .bDescriptorType = LIBUSB_DT_ENDPOINT,
      .bEndpointAddress = 0x81, .bmAttributes = LIBUSB_TRANSFER_TYPE_BULK,
      .wMaxPacketSize = 512 },
    { .bLength = 7, .bDescriptorType = LIBUSB_DT_ENDPOINT,
      .bEndpointAddress = 0x02, .bmAttributes = LIBUSB_TRANSFER_TYPE_BULK,
      .wMaxPacketSize = 512 },
};

static struct libusb_interface_descriptor altsetting = {
    .bLength = 9,
    .bDescriptorType = LIBUSB_DT_INTERFACE,
    .bInterfaceNumber = 1,
    .bAlternateSetting = 0,
    .bNumEndpoints = 2,
    .bInterfaceClass = LIBUSB_CLASS_VENDOR_SPEC,
    .endpoint = endpoints,
};

static struct libusb_interface interfaces[1] = {
    { .altsetting = &altsetting, .num_altsetting = 1 },
};

static struct libusb_config_descriptor config = {
    .bLength = 9,
    .bDescriptorType = LIBUSB_DT_CONFIG,
    .wTotalLength = 32,
    .bNumInterfaces = 1,
    .bConfigurationValue = 1,
    .interface = interfaces,
};

int libusb_get_active_config_descriptor(libusb_device *dev,
                                        struct libusb_config_descriptor **out) {
    (void)dev;
    *out = &config;
    return 0;
}

void libusb_free_config_descriptor(struct libusb_config_descriptor *cfg) {
    (void)cfg;
}

int libusb_open(libusb_device *dev, libusb_device_handle **handle) {
    (void)dev;
    *handle = FAKE_HANDLE;
    return 0;
}

void libusb_close(libusb_device_handle *handle) {
    (void)handle;
}

int libusb_kernel_driver_active(libusb_device_handle *handle, int interface) {
    (void)handle;
    (void)interface;
    return 0;
}

int libusb_detach_kernel_driver(libusb_device_handle *handle, int interface) {
    (void)handle;
    (void)interface;
    return 0;
}

int libusb_claim_interface(libusb_device_handle *handle, int interface) {
    (void)handle;
    (void)interface;
    return 0;
}

int libusb_release_interface(libusb_device_handle *handle, int interface) {
    (void)handle;
    (void)interface;
    return 0;
}

libusb_device *libusb_get_device(libusb_device_handle *handle) {
    (void)handle;
    return FAKE_DEV;
}

/* Vendor OPEN/CLOSE session requests used by the backend.  OPEN must return
 * the 5-byte descriptor 05 10 01 02 00. */
int libusb_control_transfer(libusb_device_handle *handle, uint8_t request_type,
                            uint8_t bRequest, uint16_t wValue, uint16_t wIndex,
                            unsigned char *data, uint16_t wLength,
                            unsigned int timeout) {
    (void)handle;
    (void)request_type;
    (void)wValue;
    (void)wIndex;
    (void)timeout;

    if (bRequest == 0x01) { /* BREQ_OPEN */
        static const unsigned char open_reply[5] = { 0x05, 0x10, 0x01, 0x02,
                                                     0x00 };
        if (wLength < sizeof(open_reply)) {
            return LIBUSB_ERROR_INVALID_PARAM;
        }
        memcpy(data, open_reply, sizeof(open_reply));
        return (int)sizeof(open_reply);
    }
    if (bRequest == 0x02) { /* BREQ_CLOSE */
        if (wLength >= 5) {
            memset(data, 0, 5);
            data[0] = 0x05;
            data[1] = 0x10;
            data[2] = 0x02;
            data[3] = 0x02;
        }
        return wLength < 5 ? (int)wLength : 5;
    }
    return LIBUSB_ERROR_INVALID_PARAM;
}

int libusb_bulk_transfer(libusb_device_handle *handle, unsigned char endpoint,
                         unsigned char *data, int length, int *transferred,
                         unsigned int timeout) {
    (void)handle;
    (void)timeout;

    if (endpoint & LIBUSB_ENDPOINT_IN) {
        if (in_script_pos >= in_script_len) {
            *transferred = 0;
            return LIBUSB_ERROR_TIMEOUT;
        }
        size_t n = in_script_len - in_script_pos;
        if (n > (size_t)length) {
            n = (size_t)length;
        }
        memcpy(data, in_script + in_script_pos, n);
        in_script_pos += n;
        *transferred = (int)n;
        return 0;
    }

    if ((size_t)length > sizeof(last_cmd)) {
        return LIBUSB_ERROR_INVALID_PARAM;
    }
    memcpy(last_cmd, data, (size_t)length);
    last_cmd_len = (size_t)length;
    *transferred = length;
    return 0;
}
