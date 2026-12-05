/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "FpTypes.h"

#include <aidl/android/hardware/keymaster/HardwareAuthToken.h>

#include <array>
#include <cstdint>

namespace android {
namespace fingerprint {

// The TA exchanges auth tokens as AOSP's packed hw_auth_token_t.
using TaAuthToken = std::array<uint8_t, kHwAuthTokenSize>;

// Packs the framework's token for the TA's enroll command. The byte order is
// the one the vendor session uses at the AIDL boundary; it is independent of
// the TA command layout.
TaAuthToken toTaAuthToken(const aidl::android::hardware::keymaster::HardwareAuthToken& hat);

// Unpacks the token the TA signed for a match. A fingerprint token is already
// host ordered; other types are byte swapped, as the vendor session does.
aidl::android::hardware::keymaster::HardwareAuthToken fromTaAuthToken(const TaAuthToken& raw);

}  // namespace fingerprint
}  // namespace android
