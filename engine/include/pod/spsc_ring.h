// Lock-free single-producer / single-consumer ring of fixed-size audio frames.
//
// The producer only writes head_, the consumer only writes tail_. Positions
// are monotonically increasing 64-bit frame counters, so full/empty never
// alias. Safe for exactly one producer thread and one consumer thread.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324)  // padding from alignas(64) is intended
#endif

namespace pod {

class FrameRing {
public:
    FrameRing() = default;
    FrameRing(size_t capacityFrames, size_t frameBytes) { reset(capacityFrames, frameBytes); }

    FrameRing(const FrameRing&) = delete;
    FrameRing& operator=(const FrameRing&) = delete;

    // Not thread-safe: call only while neither side is running.
    void reset(size_t capacityFrames, size_t frameBytes) {
        frameBytes_ = frameBytes;
        capacity_ = capacityFrames;
        buf_.assign(capacityFrames * frameBytes, 0);
        head_.store(0, std::memory_order_relaxed);
        tail_.store(0, std::memory_order_relaxed);
    }

    size_t capacityFrames() const { return capacity_; }
    size_t frameBytes() const { return frameBytes_; }

    // Approximate from any thread; exact from the producer (writable) or the
    // consumer (readable).
    size_t readableFrames() const {
        return static_cast<size_t>(head_.load(std::memory_order_acquire) -
                                   tail_.load(std::memory_order_acquire));
    }
    size_t writableFrames() const { return capacity_ - readableFrames(); }

    // Producer side. Writes up to `frames` frames; returns frames written.
    size_t write(const void* src, size_t frames) {
        const uint64_t h = head_.load(std::memory_order_relaxed);
        const uint64_t t = tail_.load(std::memory_order_acquire);
        const size_t n = std::min(frames, capacity_ - static_cast<size_t>(h - t));
        copyIn(static_cast<size_t>(h % capacity_), static_cast<const uint8_t*>(src), n);
        head_.store(h + n, std::memory_order_release);
        return n;
    }

    // Producer side. Writes up to `frames` frames of digital silence.
    size_t writeSilence(size_t frames) {
        const uint64_t h = head_.load(std::memory_order_relaxed);
        const uint64_t t = tail_.load(std::memory_order_acquire);
        const size_t n = std::min(frames, capacity_ - static_cast<size_t>(h - t));
        copyIn(static_cast<size_t>(h % capacity_), nullptr, n);
        head_.store(h + n, std::memory_order_release);
        return n;
    }

    // Consumer side. Reads up to `frames` frames; returns frames read.
    size_t read(void* dst, size_t frames) {
        const uint64_t t = tail_.load(std::memory_order_relaxed);
        const uint64_t h = head_.load(std::memory_order_acquire);
        const size_t n = std::min(frames, static_cast<size_t>(h - t));
        const size_t start = static_cast<size_t>(t % capacity_);
        const size_t first = std::min(n, capacity_ - start);
        auto* d = static_cast<uint8_t*>(dst);
        std::memcpy(d, &buf_[start * frameBytes_], first * frameBytes_);
        std::memcpy(d + first * frameBytes_, buf_.data(), (n - first) * frameBytes_);
        tail_.store(t + n, std::memory_order_release);
        return n;
    }

private:
    void copyIn(size_t start, const uint8_t* src, size_t n) {
        const size_t first = std::min(n, capacity_ - start);
        uint8_t* a = &buf_[start * frameBytes_];
        if (src) {
            std::memcpy(a, src, first * frameBytes_);
            std::memcpy(buf_.data(), src + first * frameBytes_, (n - first) * frameBytes_);
        } else {
            std::memset(a, 0, first * frameBytes_);
            std::memset(buf_.data(), 0, (n - first) * frameBytes_);
        }
    }

    std::vector<uint8_t> buf_;
    size_t capacity_ = 0;
    size_t frameBytes_ = 1;
    alignas(64) std::atomic<uint64_t> head_{0};
    alignas(64) std::atomic<uint64_t> tail_{0};
};

}  // namespace pod

#ifdef _MSC_VER
#pragma warning(pop)
#endif
