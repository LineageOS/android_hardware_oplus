/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#include "CallbackDispatcher.h"
#include "OperationWatchdog.h"

#include <android-base/logging.h>
#include <thread/Callable.h>
#include <cstdlib>
#include <utility>

namespace android::fingerprint {

CallbackDispatcher& CallbackDispatcher::instance() {
    // The watchdog must outlive the worker, including its last callback.
    (void)OperationWatchdog::instance();
    static CallbackDispatcher dispatcher;
    return dispatcher;
}

void CallbackDispatcher::post(std::function<void()> callback) {
    using aidl::android::hardware::biometrics::Callable;
    ++mPending;
    auto task = Callable::from([this, callback = std::move(callback)] {
        --mPending;
        mActive = true;
        OperationWatchdog::Scope deadline("CallbackDispatcher: callback exceeded 30 seconds");
        callback();
        mActive = false;
    });
    if (!mWorker.schedule(std::move(task))) {
        LOG(FATAL) << "CallbackDispatcher: cannot queue fingerprint callback";
        std::abort();
    }
}

std::string CallbackDispatcher::describeState() {
    return "callback_pending=" + std::to_string(mPending.load()) +
           " callback_active=" + std::to_string(mActive.load()) + "\n";
}

}  // namespace android::fingerprint
