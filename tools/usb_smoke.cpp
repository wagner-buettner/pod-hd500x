// Step 0 smoke test: prints the libusb version and looks for the POD HD500X.
// Read-only: opens the device and reads descriptors, claims nothing.
#include <libusb.h>

#include <cstdio>

int main() {
    const libusb_version* v = libusb_get_version();
    std::printf("libusb %u.%u.%u.%u%s\n", v->major, v->minor, v->micro, v->nano, v->rc);

    libusb_context* ctx = nullptr;
    if (int r = libusb_init_context(&ctx, nullptr, 0); r != 0) {
        std::printf("libusb_init_context failed: %s\n", libusb_error_name(r));
        return 1;
    }
    libusb_device_handle* h = libusb_open_device_with_vid_pid(ctx, 0x0E41, 0x4159);
    if (!h) {
        std::printf("POD HD500X not found or not openable (libusbK bound? POD on?)\n");
        libusb_exit(ctx);
        return 2;
    }
    libusb_device* dev = libusb_get_device(h);
    libusb_config_descriptor* cfg = nullptr;
    if (libusb_get_active_config_descriptor(dev, &cfg) == 0) {
        std::printf("POD HD500X opened: speed=%d, %u interfaces\n",
                    libusb_get_device_speed(dev), cfg->bNumInterfaces);
        for (int i = 0; i < cfg->bNumInterfaces; ++i) {
            const libusb_interface& itf = cfg->interface[i];
            for (int a = 0; a < itf.num_altsetting; ++a) {
                const libusb_interface_descriptor& d = itf.altsetting[a];
                for (int e = 0; e < d.bNumEndpoints; ++e) {
                    const libusb_endpoint_descriptor& ep = d.endpoint[e];
                    std::printf("  if %u alt %u ep 0x%02x attr 0x%02x maxpkt %u interval %u\n",
                                d.bInterfaceNumber, d.bAlternateSetting, ep.bEndpointAddress,
                                ep.bmAttributes, ep.wMaxPacketSize, ep.bInterval);
                }
            }
        }
        libusb_free_config_descriptor(cfg);
    }
    libusb_close(h);
    libusb_exit(ctx);
    return 0;
}
