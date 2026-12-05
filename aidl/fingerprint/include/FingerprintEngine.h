/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "FingerprintCommon.h"
#include "FpTypes.h"
#include "TaProtocol.h"

#include <hardware/hw_auth_token.h>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

namespace android {
namespace fingerprint {

class OplusHardwareContext;
class FingerprintNotify;

// Owns trusted commands and the optical workflow for each physical press.
class FingerprintEngine final {
  public:
    FingerprintEngine(OplusHardwareContext* context, FingerprintNotify& notify);

    FingerprintEngine(const FingerprintEngine&) = delete;
    FingerprintEngine& operator=(const FingerprintEngine&) = delete;

    // Brings the TA up: reads calibration state, loads calibration data if
    // needed and forwards the HMAC key.
    int init();

    int setActiveGroup(uint32_t groupId, const char* path);
    int preEnroll(uint64_t& challenge);
    int postEnroll();

    // Opens the enroll session in the TA, carrying the framework's auth token.
    // The algorithm stays out of enroll mode until this is sent, and rejects
    // every touch until it is.
    int enroll(const hw_auth_token_t& token, uint32_t groupId);
    int getAuthenticatorId(uint64_t& authenticatorId);

    // Opens the authenticate session in the TA for `operationId`.
    int authenticate(uint64_t operationId, uint32_t groupId);

    // Prepares AuthenticateStart before the first press when the GPIO policy allows it.
    int prepareAuthenticate();
    int enumerate(std::vector<int32_t>& fingerIds);
    int remove(uint32_t groupId, uint32_t fingerId);

    // Applies the work mode, which is what the touch handler dispatches on.
    void setWorkMode(WorkMode mode);
    WorkMode getWorkMode() const { return mWorkMode; }

    int doTouchDownEvent();
    void endContact() { mTouchReleased = true; }

    // Called by the worker, under the work gate, before a newly admitted press.
    void beginTouch() {
        mTouchReleased = false;
        mTouchActive = true;
    }
    void endTouch() { mTouchActive = false; }
    bool isTouchReleased() const { return mTouchReleased; }

    CleanupResult cancelAndRestore();

    // Cancellation requested from Binder: publish it without touching QSEE.
    // The native worker performs the ordered TA Cancel command after any
    // currently executing synchronous command returns.
    void requestCancel();
    bool isCancelled() const { return mCancelled; }
    bool calibrationReady() const { return mCalibrationReady; }
    bool hmacReady() const { return mHmacKeyReady; }

  private:
    struct CaptureResult {
        int32_t resultType = 0;

        // True when this reply requires reporting the lifted contact as too fast.
        bool touchUpTooFast = false;
    };

    int enrollDown();
    int authenticateDown();

    // Transport success alone does not make a common-result/progress field valid.
    int checkSampleQuality(int32_t result, bool reportAcquired = true);
    void notifyImageAccepted();
    int finishEnrollAttempt(bool complete);
    int finishAuthAttempt(bool authenticated);
    enum class AuthPressOutcome { NoImage, UnusableImage, NoMatch };
    int retireAuthPress(AuthPressOutcome outcome, int32_t quality = 0);
    PanelWaitResult waitForPanel(int timeoutMs);

    // Reads driver shell temperature; failure or out-of-range values use
    // the TA's unknown-temperature sentinel.
    int32_t readTemperature();

    // Ends a failed operation: reports it to the framework and aborts it in
    // the TA, so the algorithm is not left mid-operation.
    int abortEnroll(int ret);
    int abortAuth(int ret);

    int enrollFinish();
    int getFeature(WorkMode mode, uint32_t retryIndex, int32_t& result);
    int captureImg(WorkMode mode, uint32_t retryIndex, CaptureResult& result,
                   bool allowRetry = true);
    int authenticateStart(uint32_t* sampledBrightness = nullptr);
    int authenticateStudy(uint32_t fingerId);
    int authenticateStudySplit(uint32_t fingerId);
    int authenticateFinish();
    static uint32_t readCurrentBrightness();

    // Serializes one trusted command; returns zero or a transport/TA error.
    int sendTa(std::span<uint8_t> buffer);
    int sendTaLocked(std::span<uint8_t> buffer);
    int sendPressCommand(std::span<uint8_t> buffer);
    int sendCaptureCommand(std::span<uint8_t> buffer);
    template <typename Packet>
        requires requires(Packet packet) { packet.header; }
    int sendTa(Packet& packet) {
        return sendTa(ta::bytes(packet));
    }

    // Called only during init or a session setup, before touch work resumes.
    int ensureHmacKey();
    int ensureSessionReady();

    // Both calibration size limits fit within one TA packet.
    int writeCalibrationData(int fd, uint32_t total, bool& transferAttempted);

    OplusHardwareContext* mContext = nullptr;
    FingerprintNotify& mNotify;

    // Calibration is fixed at init; key provisioning can be deferred to setup.
    bool mCalibrationReady = false;
    std::atomic<bool> mHmacKeyReady{false};

    // Operation state shared by the session and the touch worker.
    std::atomic<WorkMode> mWorkMode{WorkMode::Idle};
    std::atomic<bool> mCancelled{false};

    // The setup gate hands a successful AuthenticateStart to the next press.
    struct PreparedAuthentication {
        uint64_t atUs;
        uint32_t brightness;
    };
    std::optional<PreparedAuthentication> mAuthPrepared;

    // A finger can lift while the worker is still finishing its press.
    std::atomic<bool> mTouchActive{false};
    std::atomic<bool> mTouchReleased{false};
    PanelReadyTicket mExposureTicket;  // Native worker only; immutable per press.

    // Every trusted-application command, including Cancel and Finish, passes
    // through this owner. QSEE transport locking alone does not order the TA
    // state machine when callers use different threads.
    std::mutex mCommandMutex;
    bool mCancelSent = false;  // Guarded by mCommandMutex.
};

}  // namespace fingerprint
}  // namespace android
