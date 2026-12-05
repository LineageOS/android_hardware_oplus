/*
 * Copyright (C) 2020 The Android Open Source Project
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "OplusHardwareContext.h"
#include "Session.h"

#include <aidl/android/hardware/biometrics/fingerprint/BnFingerprint.h>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace android {
namespace fingerprint {

// Top-level AIDL service. Implements
// android.hardware.biometrics.fingerprint.IFingerprint (v3), publishing one
// context and creating its exclusive per-user session.
class Fingerprint : public aidl::android::hardware::biometrics::fingerprint::BnFingerprint {
  public:
    using SensorProps = aidl::android::hardware::biometrics::fingerprint::SensorProps;
    using ISession = aidl::android::hardware::biometrics::fingerprint::ISession;
    using ISessionCallback = aidl::android::hardware::biometrics::fingerprint::ISessionCallback;

    Fingerprint();
    ~Fingerprint() override;

    // Brings up the HAL. Returns 0 on success.
    int init();

    // IFingerprint (v3).
    ndk::ScopedAStatus getSensorProps(std::vector<SensorProps>* out) override;
    ndk::ScopedAStatus createSession(int32_t sensorId, int32_t userId,
                                     const std::shared_ptr<ISessionCallback>& callback,
                                     std::shared_ptr<ISession>* out) override;
    binder_status_t dump(int fd, const char** args, uint32_t numArgs) override;

  private:
    void fillComponentInfo(SensorProps* props);

    std::unique_ptr<OplusHardwareContext> mContext;
    const int32_t mSensorId;
    std::shared_ptr<Session> mSession;
    bool mInitialized = false;
    std::mutex mSessionMutex;
};

}  // namespace fingerprint
}  // namespace android
