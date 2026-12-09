#include "pod/pod_device.h"

#include <libusb.h>

#include <cstdio>
#include <cstring>

namespace pod {

namespace {

std::string usbError(const char* what, int r) {
    return std::string(what) + ": " + libusb_error_name(r);
}

}  // namespace

std::string hexBytes(const uint8_t* p, int n) {
    std::string s;
    char b[4];
    for (int i = 0; i < n; ++i) {
        std::snprintf(b, sizeof b, i ? " %02x" : "%02x", p[i]);
        s += b;
    }
    return s;
}

void buildMonitorLevelMessage(float level01, uint8_t out[kMonitorLevelMsgBytes]) {
    if (level01 < 0.0f) level01 = 0.0f;
    if (level01 > 1.0f) level01 = 1.0f;
    const uint8_t head[12] = {0x0C, 0x00, 0x01, 0x00, 0x02, 0x00, 0x04, 0x41,
                              0x04, 0x00, 0x13, 0x00};
    std::memcpy(out, head, sizeof head);
    std::memcpy(out + 12, &level01, 4);  // float32 LE (x64 is little endian)
}

PodDevice::PodDevice(LogFn log) : log_(std::move(log)) {}

PodDevice::~PodDevice() { close(); }

bool PodDevice::open(libusb_context* ctx, float monitorLevel, std::string& error,
                     bool claimControl) {
    handle_ = libusb_open_device_with_vid_pid(ctx, kVid, kPid);
    if (!handle_) {
        error = "POD HD500X not found or not openable (POD on? libusbK bound via Zadig?)";
        return false;
    }

    // Max packet sizes of the streaming alt setting (alt 0 has no endpoints).
    libusb_config_descriptor* cfg = nullptr;
    if (int r = libusb_get_active_config_descriptor(libusb_get_device(handle_), &cfg); r != 0) {
        error = usbError("get_active_config_descriptor", r);
        close();
        return false;
    }
    for (int i = 0; i < cfg->bNumInterfaces; ++i) {
        const libusb_interface& itf = cfg->interface[i];
        for (int a = 0; a < itf.num_altsetting; ++a) {
            const libusb_interface_descriptor& d = itf.altsetting[a];
            if (d.bInterfaceNumber != kAudioInterface || d.bAlternateSetting != kAudioAltStreaming)
                continue;
            for (int e = 0; e < d.bNumEndpoints; ++e) {
                const libusb_endpoint_descriptor& ep = d.endpoint[e];
                if (ep.bEndpointAddress == kEpAudioIn) inMaxPacket_ = ep.wMaxPacketSize & 0x7FF;
                if (ep.bEndpointAddress == kEpAudioOut) outMaxPacket_ = ep.wMaxPacketSize & 0x7FF;
            }
        }
    }
    libusb_free_config_descriptor(cfg);
    if (inMaxPacket_ < kMaxFramesPerPacket * kFrameBytes ||
        outMaxPacket_ < kMaxFramesPerPacket * kFrameBytes) {
        error = "unexpected endpoint descriptors (in " + std::to_string(inMaxPacket_) +
                ", out " + std::to_string(outMaxPacket_) + ")";
        close();
        return false;
    }

    if (int r = libusb_claim_interface(handle_, kAudioInterface); r != 0) {
        error = usbError("claim audio interface", r);
        close();
        return false;
    }
    audioClaimed_ = true;
    if (int r = libusb_set_interface_alt_setting(handle_, kAudioInterface, kAudioAltStreaming);
        r != 0) {
        error = usbError("set interface 0 alt 1", r);
        close();
        return false;
    }

    if (!claimControl) {
        log_("control interface not claimed (claimControl=false): no monitor level message");
        return true;
    }
    if (int r = libusb_claim_interface(handle_, kCtrlInterface); r != 0) {
        error = usbError("claim control interface", r);
        close();
        return false;
    }
    ctrlClaimed_ = true;

    if (monitorLevel >= 0.0f) {
        drainControl("before", 2);
        if (!sendMonitorLevel(monitorLevel)) {
            error = "monitor level message failed";
            close();
            return false;
        }
        drainControl("after", 3);
    }
    return true;
}

bool PodDevice::sendMonitorLevel(float level01, bool logIt) {
    if (!ctrlClaimed_) return false;
    uint8_t msg[kMonitorLevelMsgBytes];
    buildMonitorLevelMessage(level01, msg);
    int sent = 0;
    int r = libusb_bulk_transfer(handle_, kEpCtrlOut, msg, sizeof msg, &sent, 1000);
    if (r != 0) {
        log_(usbError("monitor level bulk write", r));
        return false;
    }
    if (!logIt) return true;
    char line[64];
    std::snprintf(line, sizeof line, "Monitor level %.0f%% sent (%d bytes): ", level01 * 100.0f,
                  sent);
    log_(line + hexBytes(msg, sizeof msg));
    return true;
}

int PodDevice::readControl(uint8_t* buf, int len, unsigned timeoutMs) {
    if (!ctrlClaimed_) return -1;
    int got = 0;
    const int r = libusb_bulk_transfer(handle_, kEpCtrlIn, buf, len, &got, timeoutMs);
    if (r == LIBUSB_ERROR_TIMEOUT) return got;
    return r == 0 ? got : r;
}

void PodDevice::drainControl(const char* label, int tries) {
    uint8_t buf[512];
    for (int i = 0; i < tries; ++i) {
        int got = 0;
        int r = libusb_bulk_transfer(handle_, kEpCtrlIn, buf, sizeof buf, &got, 100);
        if (r == LIBUSB_ERROR_TIMEOUT && got == 0) continue;
        if (r != 0 && r != LIBUSB_ERROR_TIMEOUT) {
            log_(std::string("  ") + label + ": " + usbError("ctrl read", r));
            return;
        }
        log_(std::string("  ") + label + ": ctrl IN " + std::to_string(got) + " bytes: " +
             hexBytes(buf, got));
    }
}

void PodDevice::close() {
    if (!handle_) return;
    // Errors are expected here when the POD was unplugged; ignore them.
    if (audioClaimed_) {
        libusb_set_interface_alt_setting(handle_, kAudioInterface, 0);
        libusb_release_interface(handle_, kAudioInterface);
        audioClaimed_ = false;
    }
    if (ctrlClaimed_) {
        libusb_release_interface(handle_, kCtrlInterface);
        ctrlClaimed_ = false;
    }
    libusb_close(handle_);
    handle_ = nullptr;
}

}  // namespace pod
