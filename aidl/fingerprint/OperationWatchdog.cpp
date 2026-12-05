/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#include "OperationWatchdog.h"

#include <android-base/logging.h>

#include <algorithm>
#include <cstdlib>

namespace android::fingerprint {

OperationWatchdog& OperationWatchdog::instance() {
    static OperationWatchdog watchdog;
    return watchdog;
}

OperationWatchdog::OperationWatchdog() {
    mThread = std::thread(&OperationWatchdog::monitor, this);
}

OperationWatchdog::~OperationWatchdog() {
    {
        std::lock_guard lock(mMutex);
        mStopping = true;
    }
    mCondition.notify_all();
    mThread.join();
}

OperationWatchdog::Scope::Scope(const char* failure, Clock::duration timeout)
    : mId(instance().start(failure, timeout)) {}

OperationWatchdog::Scope::~Scope() {
    instance().finish(mId);
}

uint64_t OperationWatchdog::start(const char* failure, Clock::duration timeout) {
    std::lock_guard lock(mMutex);
    const uint64_t id = ++mNextId;
    mEntries.emplace(id, Entry{Clock::now() + timeout, failure});
    mCondition.notify_one();
    return id;
}

void OperationWatchdog::finish(uint64_t id) {
    std::lock_guard lock(mMutex);
    mEntries.erase(id);
    mCondition.notify_one();
}

void OperationWatchdog::monitor() {
    std::unique_lock lock(mMutex);
    while (!mStopping) {
        if (mEntries.empty()) {
            mCondition.wait(lock, [this] { return mStopping || !mEntries.empty(); });
            continue;
        }
        const auto next = std::min_element(mEntries.begin(), mEntries.end(),
                                           [](const auto& left, const auto& right) {
                                               return left.second.deadline < right.second.deadline;
                                           });
        const auto deadline = next->second.deadline;
        if (Clock::now() >= deadline) {
            // The entry is still active while this mutex is held. A completed
            // scope, or a newer call reusing the transport, cannot match it.
            LOG(FATAL) << next->second.failure;
            std::abort();
        }
        // Any change invalidates the iterator and the chosen deadline. Always
        // look up the current entries again after waking, including a timeout.
        mCondition.wait_until(lock, deadline);
    }
}

}  // namespace android::fingerprint
