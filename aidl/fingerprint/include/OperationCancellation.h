/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <atomic>

namespace android::fingerprint {

// Cancellation state is deliberately independent of Binder. The session shares
// one instance across the AIDL signal, backend and hardware controller, which
// checks it before arming input and between trusted-application commands.
class OperationCancellation {
  public:
    void request() { mRequested.store(true, std::memory_order_release); }

    bool requested() const { return mRequested.load(std::memory_order_acquire); }

  private:
    std::atomic<bool> mRequested{false};
};

}  // namespace android::fingerprint
