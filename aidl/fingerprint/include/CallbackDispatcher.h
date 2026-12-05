/*
 * Copyright (C) 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace android::fingerprint {

// External Binder calls run here, never under a session/TA lock or on the touch
// worker. FIFO delivery preserves result/cancel/closed ordering even if a
// client synchronously calls back into ISession from ISessionCallback.
class CallbackDispatcher {
  public:
    static CallbackDispatcher& instance();
    void post(std::function<void()> callback);

    // Host-test drain only; production close/worker must never wait on this.
    void waitIdle();
    std::string describeState();

  private:
    CallbackDispatcher();
    ~CallbackDispatcher();
    void run();
    std::mutex mMutex;
    std::condition_variable mCondition;
    std::condition_variable mIdle;
    std::deque<std::function<void()>> mCallbacks;
    std::thread mThread;
    bool mStopping = false;
    bool mActive = false;
};

}  // namespace android::fingerprint
