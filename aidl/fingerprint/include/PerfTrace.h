/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "TouchSource.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace android {
namespace fingerprint {

// Input counters remain available to dumpsys even when per-press timing is disabled.
class PerfTrace {
  public:
    using Source = TouchSource;
    using Clock = std::chrono::steady_clock;
    struct Counters {
        uint64_t kernelPosts = 0;
        uint64_t pointerPosts = 0;
        uint64_t kernelAccepted = 0;
        uint64_t pointerAccepted = 0;
        uint64_t dropped = 0;
    };
    struct Post {
        Source source = Source::Kernel;
        Clock::time_point postedAt;
        Counters before;
    };

    // A panel event or dropped DOWN may never start a per-press trace.
    static void input(const char* event, uint64_t operation, uint64_t lastContact);
    Post notePost(Source source, bool accepted);

    // Starts a trace for an accepted touch-down.
    void begin(const Post& post, uint64_t operation, uint64_t contact);
    bool active() const { return mActive.load(std::memory_order_relaxed); }

    // Records the time since the previous stage marker.
    void mark(const char* stage);

    // Records a TA command round trip while a trace is active.
    void recordTa(uint32_t command, uint64_t durationUs);

    // Records work done before the touch, such as AIDL setup or AuthenticateStart.
    static Clock::time_point startTime();
    void recordSetup(const char* stage, Clock::time_point start);
    void clearSetup();

    // Emits the single trace line and ends the trace.
    void finish(int result);

    // Cumulative input counts for the on-demand HAL dump.
    std::string describeCounters() const;

    static uint64_t elapsedUs(Clock::time_point start) {
        return static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start)
                        .count());
    }

  private:
    struct Stage {
        std::string name;
        uint64_t durationUs = 0;
    };

    struct TaRecord {
        uint32_t command = 0;
        uint64_t durationUs = 0;
    };

    std::atomic<bool> mActive{false};
    std::atomic<uint64_t> mKernelPosts{0};
    std::atomic<uint64_t> mPointerPosts{0};
    std::atomic<uint64_t> mKernelAccepted{0};
    std::atomic<uint64_t> mPointerAccepted{0};
    std::atomic<uint64_t> mDropped{0};

    std::mutex mMutex;
    Clock::time_point mStart;
    Clock::time_point mLast;
    uint64_t mResultQueuedUs = 0;
    uint64_t mOperation = 0;
    uint64_t mContact = 0;
    Source mSource = Source::Kernel;
    Counters mBefore;
    std::vector<Stage> mStages;
    std::vector<TaRecord> mTa;
    std::vector<std::pair<std::string, uint64_t>> mSetup;
};

}  // namespace fingerprint
}  // namespace android
