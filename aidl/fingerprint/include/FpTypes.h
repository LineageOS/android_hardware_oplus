/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

/*
 * Shared value types for the OPLUS UFF fingerprint HAL. Numeric values that do
 * not come from an AOSP header were recovered from the vendor service.
 */

#include <aidl/android/hardware/biometrics/fingerprint/Error.h>
#include <hardware/hw_auth_token.h>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace android {
namespace fingerprint {

using FingerprintError = aidl::android::hardware::biometrics::fingerprint::Error;

constexpr size_t kHwAuthTokenSize = sizeof(hw_auth_token_t);
constexpr size_t kAuthTokenMacSize = sizeof(hw_auth_token_t::hmac);

// ---------------------------------------------------------------------------
// Trusted-application identities
// ---------------------------------------------------------------------------

// Canonical firmware images. Only the discovery resolver interprets raw
// table indices, which vary by firmware and differ from kernel vendor IDs.
enum class TaName : int32_t {
    UffSpi = 0,    // "uff_spi"
    UffGx = 1,     // "uff_gx"
    UffJv = 2,     // "uff_jv"
    UffQcom = 13,  // "uff_qcom" (modern table only)
};

// Firmware basename for a resolved image.
std::string_view taNameToString(TaName name);

// ---------------------------------------------------------------------------
// Fingerprint working modes
// ---------------------------------------------------------------------------

enum class WorkMode : int32_t {
    Idle = 0,
    // Sent to the TA in the capture and get-feature commands; the algorithm
    // only accepts these two values there.
    Enroll = 2,
    Authenticate = 3,
    // Keyguard interaction detection: no TA command. A touch-down is reported
    // as onInteractionDetected() and the framework starts the real
    // authentication; the value is the vendor's.
    Detect = 17,
};

// Cleanup has three independent effects. A successful TA Cancel must not hide
// a failed touch-report disarm or prevent retrying the configured GPIO idle.
struct CleanupResult {
    int taStatus = 0;
    int touchStatus = 0;
    int resetStatus = 0;

    bool ok() const { return taStatus == 0 && touchStatus == 0 && resetStatus == 0; }
    int status() const {
        if (taStatus != 0) return taStatus;
        return touchStatus != 0 ? touchStatus : resetStatus;
    }
};

}  // namespace fingerprint
}  // namespace android
