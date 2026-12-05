/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <aidl/android/hardware/biometrics/common/BnCancellationSignal.h>

#include <atomic>
#include <functional>

namespace android {
namespace fingerprint {

// One-shot framework token. Its closure holds a weak session and operation
// generation so a stale signal cannot cancel a successor operation.
class CancellationSignal
    : public aidl::android::hardware::biometrics::common::BnCancellationSignal {
  public:
    explicit CancellationSignal(std::function<void()> onCancel);
    ndk::ScopedAStatus cancel() override;

  private:
    std::function<void()> mOnCancel;
    std::atomic<bool> mCancelled{false};
};

}  // namespace fingerprint
}  // namespace android
