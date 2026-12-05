/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <aidl/android/hardware/biometrics/fingerprint/FingerprintSensorType.h>
#include <aidl/android/hardware/biometrics/fingerprint/SensorLocation.h>

#include <cstdint>
#include <string>
#include <vector>

namespace android {
namespace fingerprint {

struct TaIdentity;

// Configuration resolved from persistent properties and the selected TA.
class FingerprintConfig {
  public:
    enum class ResetGpioPolicy { RaiseOnly, RaiseAndRelease };
    using SensorLocation = aidl::android::hardware::biometrics::fingerprint::SensorLocation;

    FingerprintConfig() = default;

    int init();

    // Sends the TA base configuration and queries the TA config fields. Must
    // run after the CA has started the TA.
    int taConfigInit(class FpCa* ca, const TaIdentity& identity);

    using SensorType = aidl::android::hardware::biometrics::fingerprint::FingerprintSensorType;
    SensorType sensorTypeEnum() const;

    const std::vector<SensorLocation>& sensorLocations() const { return mSensorLocations; }

    std::string version() const { return mVersion; }
    std::string sensorType() const { return mSensorType; }

    // Only selector value 1 defers provisioning; all other values fetch at init.
    uint32_t hmacKeyDelay() const { return mHmacKeyDelay; }
    bool supportsTouchUpStatus() const { return mSupportsTouchUpStatus; }
    bool isLegacyUffTa() const { return mLegacyUffTa; }
    bool studySplitEnabled() const { return mStudySplitEnabled; }
    ResetGpioPolicy resetGpioPolicy() const { return mResetGpioPolicy; }
    uint32_t captureSettleDelayMs() const { return mCaptureSettleDelayMs; }

  private:
    // Resolved once before publication. Readers never combine two property
    // generations, or let a failed publish override fresh TA data with stale
    // persistent properties.
    std::vector<SensorLocation> mSensorLocations;

    std::string mVersion;
    std::string mSensorType;

    uint32_t mHmacKeyDelay = 0;
    bool mSupportsTouchUpStatus = true;
    bool mLegacyUffTa = false;
    bool mStudySplitEnabled = false;

    // Stock asserts HIGH on contact; selector 80 controls only whether the HAL
    // also owns the LOW idle transition. Unknown retains high-only behavior.
    ResetGpioPolicy mResetGpioPolicy = ResetGpioPolicy::RaiseOnly;

    // Stock V1/V2 use 15 ms when selector 42 is unavailable or zero.
    uint32_t mCaptureSettleDelayMs = 15;
};

}  // namespace fingerprint
}  // namespace android
