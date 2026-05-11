#pragma once

#include <atomic>
#include <cstdint>
#include <windows.h>
#include "capture/CapturedFrame.h"

namespace uvc {

// Single-slot latest-value channel (SPSC).
// Producer publishes a heap-allocated CapturedFrame; if a previous frame is
// still pending, the producer reclaims and deletes it (drop-old policy).
// Consumer atomically takes the current frame, processes it, then deletes.
// An auto-reset event is fired on each publish so the consumer can wait on
// it (in addition to the swapchain waitable) and respond immediately to a
// fresh frame instead of waiting for the next display refresh.
class FrameSlot {
public:
    FrameSlot() {
        newFrame_ = CreateEventW(nullptr, /*manualReset=*/FALSE,
                                 /*initialState=*/FALSE, nullptr);
    }
    ~FrameSlot() {
        delete slot_.exchange(nullptr, std::memory_order_acq_rel);
        if (newFrame_) CloseHandle(newFrame_);
    }

    FrameSlot(const FrameSlot&) = delete;
    FrameSlot& operator=(const FrameSlot&) = delete;

    HANDLE newFrameEvent() const noexcept { return newFrame_; }

    // Returns the displaced frame (caller owns it). nullptr if slot was empty.
    [[nodiscard]] CapturedFrame* publish(CapturedFrame* fresh) noexcept {
        CapturedFrame* old = slot_.exchange(fresh, std::memory_order_acq_rel);
        if (newFrame_) SetEvent(newFrame_);
        return old;
    }

    // Returns nullptr if no fresh frame.
    [[nodiscard]] CapturedFrame* take() noexcept {
        return slot_.exchange(nullptr, std::memory_order_acq_rel);
    }

    // Stats (loosely consistent, only for UI).
    uint64_t produced() const noexcept { return produced_.load(std::memory_order_relaxed); }
    uint64_t consumed() const noexcept { return consumed_.load(std::memory_order_relaxed); }
    uint64_t dropped()  const noexcept { return dropped_.load(std::memory_order_relaxed); }

    void note_produced(bool dropped) noexcept {
        produced_.fetch_add(1, std::memory_order_relaxed);
        if (dropped) dropped_.fetch_add(1, std::memory_order_relaxed);
    }
    void note_consumed() noexcept {
        consumed_.fetch_add(1, std::memory_order_relaxed);
    }

private:
    std::atomic<CapturedFrame*> slot_{nullptr};
    HANDLE newFrame_ = nullptr;
    std::atomic<uint64_t> produced_{0};
    std::atomic<uint64_t> consumed_{0};
    std::atomic<uint64_t> dropped_{0};
};

}  // namespace uvc
