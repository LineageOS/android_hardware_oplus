/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <mutex>
#include <thread>

namespace android::fingerprint {

// Supervises blocking work without abandoning threads or their live buffers.
// Idle instances sleep indefinitely; starting or finishing a scope wakes the
// monitor to recalculate the earliest deadline under the same mutex.
class OperationWatchdog {
  public:
    static constexpr auto kDefaultTimeout = std::chrono::seconds(30);
    static OperationWatchdog& instance();

    class Scope {
      public:
        // failure must outlive the scope; production callers pass literals.
        explicit Scope(const char* failure,
                       std::chrono::steady_clock::duration timeout = kDefaultTimeout);
        ~Scope();
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

      private:
        uint64_t mId;
    };

  private:
    using Clock = std::chrono::steady_clock;
    struct Entry {
        Clock::time_point deadline;
        const char* failure;
    };

    OperationWatchdog();
    ~OperationWatchdog();
    uint64_t start(const char* failure, Clock::duration timeout);
    void finish(uint64_t id);
    void monitor();

    std::mutex mMutex;
    std::condition_variable mCondition;
    std::map<uint64_t, Entry> mEntries;
    std::thread mThread;
    uint64_t mNextId = 0;
    bool mStopping = false;
};

}  // namespace android::fingerprint
