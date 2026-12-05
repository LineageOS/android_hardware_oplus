/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "FpTypes.h"

#include <aidl/android/hardware/biometrics/fingerprint/AcquiredInfo.h>

#include <array>
#include <cstdint>
#include <functional>
#include <vector>

namespace android::fingerprint {

// Domain events are the only values the hardware controller sends to the
// AIDL adapter. Event kinds are local symbolic tags; Session.cpp performs the
// final conversion to the frozen V3 callback surface. The controller itself
// does not own an ISessionCallback.
struct SessionEvent {
    enum class Type {
        ChallengeGenerated,
        ChallengeRevoked,
        Acquired,
        EnrollmentProgress,
        AuthenticationSucceeded,
        AuthenticationFailed,
        InteractionDetected,
        Error,
        LockoutCleared,
        LockoutTimed,
        LockoutPermanent,
        EnrollmentsEnumerated,
        EnrollmentsRemoved,
        AuthenticatorIdRetrieved,
        AuthenticatorIdInvalidated,
        SessionClosed,
    };

    Type type;
    int64_t value = 0;
    FingerprintError error = FingerprintError::UNKNOWN;
    aidl::android::hardware::biometrics::fingerprint::AcquiredInfo acquiredInfo =
            aidl::android::hardware::biometrics::fingerprint::AcquiredInfo::UNKNOWN;
    int32_t vendorCode = 0;
    int32_t remaining = 0;
    uint32_t fid = 0;
    std::array<uint8_t, kHwAuthTokenSize> token = {};
    std::vector<int32_t> enrollmentIds;
};

using SessionEventSink = std::function<void(SessionEvent)>;

}  // namespace android::fingerprint
