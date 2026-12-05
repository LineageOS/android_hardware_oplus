/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <string>
#include <thread/WorkerThread.h>

namespace android::fingerprint {

// External Binder calls run here, never under a session/TA lock or on the touch
// worker. FIFO delivery preserves result/cancel/closed ordering even if a
// client synchronously calls back into ISession from ISessionCallback.
class CallbackDispatcher {
  public:
    static CallbackDispatcher& instance();
    void post(std::function<void()> callback);

    std::string describeState();

  private:
    CallbackDispatcher() = default;
    std::atomic<size_t> mPending{0};
    std::atomic<bool> mActive{false};
    // Destroy first so an executing callback joins before its counters go away.
    aidl::android::hardware::biometrics::WorkerThread mWorker{256};
};

}  // namespace android::fingerprint
