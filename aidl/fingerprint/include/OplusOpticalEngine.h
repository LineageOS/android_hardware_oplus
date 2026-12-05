/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "FingerprintEngine.h"

#include <optional>
#include <cstdint>

namespace android {
namespace fingerprint {

// UDFPS (optical under-display) policy: drives the capture/enroll/authenticate sequence
// that runs when a display touch is reported.
class OplusOpticalEngine : public FingerprintEngine {
  public:
    explicit OplusOpticalEngine(OplusHardwareContext* context);

    int enrollDown() override;
    int prepareAuthenticate() override;
    int authenticateDown() override;

  private:
    int authenticateStart();

    // Transport success alone does not make a common-result/progress field valid.
    int checkSampleQuality(int32_t result, bool reportAcquired = true);
    void notifyImageAccepted();
    int finishEnrollAttempt(bool complete);
    int finishAuthAttempt(bool authenticated);
    enum class AuthPressOutcome { NoImage, UnusableImage, NoMatch };
    int retireAuthPress(AuthPressOutcome outcome, int32_t quality = 0);
    PanelWaitResult waitForPanel(int timeoutMs);
    void cancelChecked(const char* operation);

    // Reads driver shell temperature; failure or out-of-range values use
    // the TA's unknown-temperature sentinel.
    void refreshTemperature();

    // Ends a failed operation: reports it to the framework and aborts it in
    // the TA, so the algorithm is not left mid-operation.
    int abortEnroll(int ret);
    int abortAuth(int ret);

    // Set when AuthenticateStart has already been sent for the current
    // authentication. Consumed by the touch worker, which falls back to
    // sending it if the pre-arm did not run, failed or is stale.
    struct PreparedAuthentication {
        uint64_t atUs;
        uint32_t brightness;
    };

    // Setup and the worker hand off this value through the context setup gate.
    std::optional<PreparedAuthentication> mAuthPrepared;
};

}  // namespace fingerprint
}  // namespace android
