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

// Reverse-engineered, unverified against a public vendor header: image-table
// indices from the original HAL. These are NOT the kernel fp_vendor_t values
// (kernel value 2 is FPC_1140, whereas this table's 2 selects uff_jv).
enum class TaName : int32_t {
    UffSpi = 0,      // "uff_spi"
    UffGx = 1,       // "uff_gx"
    UffJv = 2,       // "uff_jv"
    UffJvAlt = 3,    // "uff_jv"
    UffSilead = 4,   // "uff_silead"
    UffEgis = 5,     // "uff_egis"
    UffSilead2 = 6,  // "uff_silead"
    UffGxAlt = 7,    // "uff_gx"
    UffFpc = 8,      // "uff_fpc"
    UffEgis2 = 9,    // "uff_egis"
    UffJv2 = 10,     // "uff_jv"
    UffJv3 = 11,     // "uff_jv"
    UffJv4 = 12,     // "uff_jv"
    UffQcom = 13,    // "uff_qcom"
    UffGx2 = 14,     // "uff_gx"
    UffJv5 = 15,     // "uff_jv"
    Max = 16,
};

// Concrete TA image name for a table index.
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
