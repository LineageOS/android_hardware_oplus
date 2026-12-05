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
#include <functional>
#include <mutex>
#include <utility>

namespace android {
namespace fingerprint {

using AcquiredInfo = aidl::android::hardware::biometrics::fingerprint::AcquiredInfo;

/*
 * Internal event consumed by OplusSessionBackend. It does not cross Binder;
 * SessionEvent is the separate backend-to-AIDL adapter value. Neither local
 * event type has a wire-exact layout.
 */
struct FingerprintMsg {
    enum class Type {
        Unknown,
        Acquired,
        EnrollmentProgress,
        Authenticated,
        InteractionDetected,
        BeginEnrollmentCommit,
        InputLost,
        Error
    };
    Type type = Type::Unknown;
    uint32_t fid = 0;
    AcquiredInfo acquiredInfo = AcquiredInfo::UNKNOWN;
    int32_t vendorCode = 0;
    bool enrollmentOnly = false;
    FingerprintError error = FingerprintError::UNKNOWN;
    int32_t remaining = 0;
    std::array<uint8_t, kHwAuthTokenSize> token = {};
};

// Translates TA results into FingerprintMsg events and hands them to the
// registered callback.
class FingerprintNotify {
  public:
    // bool supplies synchronous commit admission / input-loss disposition.
    // Ordinary notification producers ignore it; external Binder stays queued.
    using Callback = std::function<bool(const FingerprintMsg&)>;

    FingerprintNotify() = default;

    // Detach drains synchronous internal result handling. The target may take
    // the session notification lock, persist lockout state, or issue bounded
    // TA/device cleanup before queueing external Binder work. It must not
    // reenter setNotify or emit on this same nonrecursive slot.
    void setNotify(Callback callback);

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
    bool emit(const FingerprintMsg& message);

    std::mutex mCallbackMutex;
    Callback mCallback;
};

}  // namespace fingerprint
}  // namespace android
