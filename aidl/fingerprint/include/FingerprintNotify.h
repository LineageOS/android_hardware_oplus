/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <aidl/android/hardware/biometrics/fingerprint/AcquiredInfo.h>
#include "FpTypes.h"

#include <array>
#include <cstdint>
#include <mutex>

namespace android {
namespace fingerprint {

using AcquiredInfo = aidl::android::hardware::biometrics::fingerprint::AcquiredInfo;

class OplusSessionBackend;

// The worker and input reader report to one session. Detaching waits for any
// local result handling to finish; Binder callbacks always run separately.
class FingerprintNotify {
  public:
    void attach(OplusSessionBackend* session);

    void notifyEnrollResult(uint32_t fid, int32_t remaining);
    bool tryBeginEnrollmentCommit();
    bool notifyInputLost();
    void notifyAuthResult(uint32_t fid, const std::array<uint8_t, kHwAuthTokenSize>& token);

    // Reports that the image for this press was captured and accepted, so the
    // framework may stop illuminating the sensor.
    void notifyAcquiredGood();

    // Reports a touch from the keyguard's interaction-detect mode.
    void notifyInteractionDetected();

    // Reports a failure to the framework. Takes an
    // android.hardware.biometrics.fingerprint.Error value; without it a failed
    // capture leaves the client waiting until its watchdog fires.
    void notifyError(FingerprintError error);

    // Selects acquired guidance or the enrollment error. Returns whether a
    // notification was selected; callback registration/delivery is separate.
    bool checkAcquiredInfo(int32_t code, bool includeEnrollmentHints = true);
    void notifyInsufficient();

  private:
    void notifyAcquiredInfo(AcquiredInfo info, int32_t vendorCode, bool enrollmentOnly);
    template <typename Action>
    bool withOperation(Action action);

    std::mutex mCallbackMutex;
    OplusSessionBackend* mSession = nullptr;  // Protected until detach.
};

}  // namespace fingerprint
}  // namespace android
