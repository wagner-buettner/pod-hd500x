// Private to the engine library: backend factories and shared constants.
#pragma once

#include "pod/usb_engine.h"

#include <chrono>
#include <memory>

namespace pod {

// Transfer-level errors in a row before the device is considered gone (on
// Windows an unplug does not always report a "no device" error).
constexpr int kMaxConsecutiveErrors = 64;
// How long stop() waits for cancelled transfers to complete.
constexpr auto kCancelGrace = std::chrono::seconds(2);

std::unique_ptr<UsbEngine> makeLibusbEngine(LogFn log);
std::unique_ptr<UsbEngine> makeUsbkEngine(LogFn log);

}  // namespace pod
