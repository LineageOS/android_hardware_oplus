/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <aidl/android/hardware/keymaster/HardwareAuthToken.h>
#include <hardware/hw_auth_token.h>

namespace android {
namespace fingerprint {

// Packs the framework's token for the TA's enroll command. The byte order is
// the one the vendor session uses at the AIDL boundary; it is independent of
// the TA command layout.
hw_auth_token_t toTaAuthToken(const aidl::android::hardware::keymaster::HardwareAuthToken& hat);

// Unpacks the token the TA signed for a match. A host-ordered fingerprint
// token is accepted unchanged; every other encoding is byte swapped.
aidl::android::hardware::keymaster::HardwareAuthToken fromTaAuthToken(const hw_auth_token_t& token);

}  // namespace fingerprint
}  // namespace android
