/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "FingerprintCommon.h"
#include "FpTypes.h"
#include "TaProtocol.h"

#include <array>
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
    struct CaptureResult {
        int32_t resultType = 0;

        // True when this reply requires reporting the lifted contact as too fast.
        bool touchUpTooFast = false;
    };

    explicit FingerprintEngine(OplusHardwareContext* context);
    ~FingerprintEngine();

    FingerprintEngine(const FingerprintEngine&) = delete;
    FingerprintEngine& operator=(const FingerprintEngine&) = delete;

    void setNotify(FingerprintNotify* notify) { mNotify = notify; }

    // Brings the TA up: reads calibration state, loads calibration data if
    // needed and forwards the HMAC key.
    int init();

    int setActiveGroup(uint32_t groupId, const char* path);
    int preEnroll(uint64_t* challenge);
    int postEnroll();

    // Opens the enroll session in the TA, carrying the framework's auth token.
    // The algorithm stays out of enroll mode until this is sent, and rejects
    // every touch until it is.
    int enroll(const std::array<uint8_t, kHwAuthTokenSize>& token, uint32_t groupId);
    int getAuthenticatorId(uint64_t* authenticatorId);

    // Opens the authenticate session in the TA for `operationId`.
    int authenticate(uint64_t operationId, uint32_t groupId);

    // Runs the sensor-specific setup that can happen before a touch. The
    // optical core uses it to start the TA authentication, so the touch path
    // only has to capture; if this did not run, the touch path starts it.
    int prepareAuthenticate();
    int enumerate(std::vector<int32_t>* fingerIds);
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

    // Retires the current operation after transport event loss. Does not call
    // the TA on the input reader; cleanup runs on the worker/setup path.
    void onInputEventsLost();

    int cancel();
    CleanupResult cancelAndRestore();

    // Cancellation requested from Binder: publish it without touching QSEE.
    // The native worker performs the ordered TA Cancel command after any
    // currently executing synchronous command returns.
    void requestCancel();
    bool isCancelled() const { return mCancelled; }
    bool calibrationReady() const { return mCalibrationReady; }
    bool hmacReady() const { return mHmacKeyReady; }

  private:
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

    int setEnrollTemperature(int32_t temperature);
    int enrollSaveTemplate();
    int enrollFinish();
    int getFeature(WorkMode mode, uint32_t retryIndex, int32_t* result);
    int captureImg(WorkMode mode, uint32_t retryIndex, CaptureResult* result,
                   bool allowRetry = true);
    int transTouchUpStatusAndFinish(int32_t* retry);
    int authenticateStart();
    int authenticateStudy(uint32_t fingerId);
    int authenticateStudySplit(uint32_t fingerId);
    int authenticateFinish();
    static uint32_t readCurrentBrightness();

    // Serializes one trusted command; returns zero or a transport/TA error.
    int sendTa(std::span<uint8_t> buffer);
    int sendPressCommand(std::span<uint8_t> buffer);
    int sendCaptureCommand(std::span<uint8_t> buffer);
    template <typename Packet>
        requires requires(Packet packet) { packet.header; }
    int sendTa(Packet& packet) {
        return sendTa(ta::bytes(packet));
    }

    // Called only during init or a session setup, before touch work resumes.
    int ensureHmacKey();

    // Streams a calibration blob to the TA in chunks.
    int writeCalibrationData(int fd, uint32_t total, bool& transferAttempted);

    // Reports a failed capture to the framework. Without it a failure leaves
    // the client waiting until its watchdog fires.
    void reportError(FingerprintError error);
    OplusHardwareContext* mContext = nullptr;
    FingerprintNotify* mNotify = nullptr;

    // Set by the session (operation start, cancel, close) and read by the
    // touch thread, so it has to be atomic.
    std::atomic<WorkMode> mWorkMode{WorkMode::Idle};
    static constexpr int32_t kUnknownTemperature = 1000;
    int32_t mTemperature = kUnknownTemperature;
    uint32_t mAuthStartBrightness = 0;
    std::atomic<bool> mCancelled = false;
    std::atomic<bool> mCancelSent = false;
    std::atomic<bool> mHmacKeyReady{false};
    bool mCalibrationReady = false;
    std::atomic<bool> mTouchReleased{false};
    std::atomic<bool> mTouchActive{false};
    PanelReadyTicket mExposureTicket;  // Native worker only; immutable per press.
    // Every trusted-application command, including Cancel and Finish, passes
    // through this owner. QSEE transport locking alone does not order the TA
    // state machine when callers use different threads.
    std::mutex mCommandMutex;

    int sendTaLocked(std::span<uint8_t> buffer);
};

}  // namespace fingerprint
}  // namespace android
