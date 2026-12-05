/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <thread/WorkerThread.h>
#include <atomic>
#include <functional>
#include <string>

namespace android::fingerprint {

// Executes queued tasks in FIFO order. External Binder calls run here; Session
// may suppress delivery after close.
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
