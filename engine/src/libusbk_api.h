// Minimal runtime binding to libusbK.dll (libusbK 3.x, installed in
// System32 by Zadig together with the libusbK driver).
//
// Only what the usbk backend needs. Handles are opaque; the structures below
// mirror libusbK's lusbk_shared.h / lusbk_usb.h (the same layout libusb's
// Windows backend uses in os/windows_winusb.h).
#pragma once

#include <windows.h>

#include <string>

namespace pod::usbk {

using KLST_HANDLE = void*;
using KLST_DEVINFO_HANDLE = void*;
using KUSB_HANDLE = void*;

// One iso packet: absolute offset into the transfer buffer, actual length
// (IN, filled on completion) and USBD status (low 16 bits, 0 = success).
struct KISO_PACKET {
    UINT Offset;
    USHORT Length;
    USHORT Status;
};

constexpr int KISO_FLAG_NONE = 0;
constexpr int KISO_FLAG_SET_START_FRAME = 1;

// Header of an iso transfer context; NumberOfPackets KISO_PACKETs follow.
// On completion StartFrame holds the USB frame (1 ms) where the transfer
// was scheduled.
struct KISO_CONTEXT {
    int Flags;
    UINT StartFrame;
    SHORT ErrorCount;
    SHORT NumberOfPackets;
    UINT UrbHdrStatus;
    // KISO_PACKET IsoPackets[NumberOfPackets];
};
static_assert(sizeof(KISO_PACKET) == 8, "KISO_PACKET layout");
static_assert(sizeof(KISO_CONTEXT) == 16, "KISO_CONTEXT layout");

inline KISO_PACKET* isoPackets(KISO_CONTEXT* c) { return reinterpret_cast<KISO_PACKET*>(c + 1); }

// WINUSB_PIPE_INFORMATION
struct PipeInformation {
    int PipeType;  // 1 = isochronous, 2 = bulk, 3 = interrupt
    UCHAR PipeId;
    USHORT MaximumPacketSize;
    UCHAR Interval;
};

struct Api {
    BOOL(WINAPI* LstK_Init)(KLST_HANDLE* list, int flags) = nullptr;
    BOOL(WINAPI* LstK_FindByVidPid)(KLST_HANDLE list, INT vid, INT pid,
                                     KLST_DEVINFO_HANDLE* info) = nullptr;
    BOOL(WINAPI* LstK_Free)(KLST_HANDLE list) = nullptr;
    BOOL(WINAPI* UsbK_Init)(KUSB_HANDLE* handle, KLST_DEVINFO_HANDLE info) = nullptr;
    BOOL(WINAPI* UsbK_Free)(KUSB_HANDLE handle) = nullptr;
    BOOL(WINAPI* UsbK_ClaimInterface)(KUSB_HANDLE, UCHAR numberOrIndex, BOOL isIndex) = nullptr;
    BOOL(WINAPI* UsbK_ReleaseInterface)(KUSB_HANDLE, UCHAR numberOrIndex, BOOL isIndex) = nullptr;
    BOOL(WINAPI* UsbK_SetAltInterface)(KUSB_HANDLE, UCHAR numberOrIndex, BOOL isIndex,
                                       UCHAR altSetting) = nullptr;
    BOOL(WINAPI* UsbK_QueryPipe)(KUSB_HANDLE, UCHAR altSetting, UCHAR pipeIndex,
                                 PipeInformation* info) = nullptr;
    BOOL(WINAPI* UsbK_IsoReadPipe)(KUSB_HANDLE, UCHAR pipeId, PUCHAR buffer, UINT length,
                                   LPOVERLAPPED ovl, KISO_CONTEXT* iso) = nullptr;
    BOOL(WINAPI* UsbK_IsoWritePipe)(KUSB_HANDLE, UCHAR pipeId, PUCHAR buffer, UINT length,
                                    LPOVERLAPPED ovl, KISO_CONTEXT* iso) = nullptr;
    BOOL(WINAPI* UsbK_ReadPipe)(KUSB_HANDLE, UCHAR pipeId, PUCHAR buffer, UINT length,
                                PUINT transferred, LPOVERLAPPED ovl) = nullptr;
    BOOL(WINAPI* UsbK_WritePipe)(KUSB_HANDLE, UCHAR pipeId, PUCHAR buffer, UINT length,
                                 PUINT transferred, LPOVERLAPPED ovl) = nullptr;
    BOOL(WINAPI* UsbK_GetOverlappedResult)(KUSB_HANDLE, LPOVERLAPPED ovl, PUINT transferred,
                                           BOOL wait) = nullptr;
    BOOL(WINAPI* UsbK_AbortPipe)(KUSB_HANDLE, UCHAR pipeId) = nullptr;
    BOOL(WINAPI* UsbK_GetCurrentFrameNumber)(KUSB_HANDLE, PUINT frameNumber) = nullptr;

    // Loads libusbK.dll from System32 and resolves every function. The DLL
    // stays loaded for the life of the process.
    bool load(std::string& error) {
        if (loaded) return true;
        HMODULE m = LoadLibraryExW(L"libusbK.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!m) {
            error = "libusbK.dll not found in System32 (is the POD bound to libusbK with Zadig?)";
            return false;
        }
        bool ok = true;
        auto get = [&](auto& fn, const char* name) {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(
                reinterpret_cast<void*>(GetProcAddress(m, name)));
            if (!fn) {
                ok = false;
                error = std::string("libusbK.dll lacks ") + name;
            }
        };
        get(LstK_Init, "LstK_Init");
        get(LstK_FindByVidPid, "LstK_FindByVidPid");
        get(LstK_Free, "LstK_Free");
        get(UsbK_Init, "UsbK_Init");
        get(UsbK_Free, "UsbK_Free");
        get(UsbK_ClaimInterface, "UsbK_ClaimInterface");
        get(UsbK_ReleaseInterface, "UsbK_ReleaseInterface");
        get(UsbK_SetAltInterface, "UsbK_SetAltInterface");
        get(UsbK_QueryPipe, "UsbK_QueryPipe");
        get(UsbK_IsoReadPipe, "UsbK_IsoReadPipe");
        get(UsbK_IsoWritePipe, "UsbK_IsoWritePipe");
        get(UsbK_ReadPipe, "UsbK_ReadPipe");
        get(UsbK_WritePipe, "UsbK_WritePipe");
        get(UsbK_GetOverlappedResult, "UsbK_GetOverlappedResult");
        get(UsbK_AbortPipe, "UsbK_AbortPipe");
        get(UsbK_GetCurrentFrameNumber, "UsbK_GetCurrentFrameNumber");
        loaded = ok;
        return ok;
    }
    bool loaded = false;
};

}  // namespace pod::usbk
