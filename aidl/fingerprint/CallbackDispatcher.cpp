/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#include "CallbackDispatcher.h"
#include "OperationWatchdog.h"

#include <android-base/logging.h>
#include <cstdlib>
#include <utility>

namespace android::fingerprint {
namespace {
constexpr size_t kMaxPendingCallbacks = 256;
}

CallbackDispatcher& CallbackDispatcher::instance() {
    static CallbackDispatcher dispatcher;
    return dispatcher;
}

CallbackDispatcher::CallbackDispatcher() {
    // Construct the watchdog before this singleton so it outlives our worker.
    (void)OperationWatchdog::instance();
    mThread = std::thread(&CallbackDispatcher::run, this);
}

CallbackDispatcher::~CallbackDispatcher() {
    {
        std::lock_guard lock(mMutex);
        mStopping = true;
        mCallbacks.clear();
    }
    mCondition.notify_all();
    mIdle.notify_all();
    mThread.join();
}

void CallbackDispatcher::post(std::function<void()> callback) {
    {
        std::lock_guard lock(mMutex);
        if (mStopping) return;
        if (mCallbacks.size() >= kMaxPendingCallbacks) {
            LOG(FATAL) << "CallbackDispatcher: blocked callback queue exceeded 256 "
                          "deliveries";
            std::abort();
        }
        mCallbacks.push_back(std::move(callback));
    }
    mCondition.notify_one();
}

std::string CallbackDispatcher::describeState() {
    std::unique_lock lock(mMutex, std::try_to_lock);
    if (!lock.owns_lock()) return "callback_state=busy\n";
    return "callback_pending=" + std::to_string(mCallbacks.size()) +
           " callback_active=" + std::to_string(mActive) + "\n";
}

void CallbackDispatcher::waitIdle() {
    // Never wait for the dispatcher from one of its own callbacks.
    if (std::this_thread::get_id() == mThread.get_id()) return;
    std::unique_lock lock(mMutex);
    mIdle.wait(lock, [this] { return !mActive && mCallbacks.empty(); });
}

void CallbackDispatcher::run() {
    for (;;) {
        std::function<void()> callback;
        {
            std::unique_lock lock(mMutex);
            mCondition.wait(lock, [this] { return mStopping || !mCallbacks.empty(); });
            if (mCallbacks.empty() && mStopping) return;
            callback = std::move(mCallbacks.front());
            mCallbacks.pop_front();
            mActive = true;
        }
        {
            OperationWatchdog::Scope deadline(
                    "CallbackDispatcher: callback exceeded 30 seconds; restarting HAL");
            callback();
        }
        {
            std::lock_guard lock(mMutex);
            mActive = false;
        }
        mIdle.notify_all();
    }
}

}  // namespace android::fingerprint
