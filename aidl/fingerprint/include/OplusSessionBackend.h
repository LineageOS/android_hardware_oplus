/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "FingerprintNotify.h"
#include "LockoutTracker.h"
#include "OperationCancellation.h"
#include "SessionEvents.h"

#include <aidl/android/hardware/biometrics/common/ICancellationSignal.h>
#include <aidl/android/hardware/biometrics/common/DisplayState.h>
#include <aidl/android/hardware/biometrics/common/OperationContext.h>
#include <aidl/android/hardware/biometrics/fingerprint/PointerContext.h>
#include <aidl/android/hardware/keymaster/HardwareAuthToken.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <utility>
#include <vector>

namespace android {
namespace fingerprint {

class OplusHardwareContext;
struct OpticalInputPolicy;

// Per-session Oplus hardware backend used by the AIDL V3 Session adapter. It
// owns the user's active operation, challenge admission and lockout; Session
// remains the generated Binder interface implementation.
class OplusSessionBackend : public std::enable_shared_from_this<OplusSessionBackend> {
  public:
    using ICancellationSignal = aidl::android::hardware::biometrics::common::ICancellationSignal;

    OplusSessionBackend(OplusHardwareContext* context, int32_t sensorId, int32_t userId);
    ~OplusSessionBackend();

    int init();
    bool activate(SessionEventSink sink);
    uint64_t authenticationContextRevision() const;

    ndk::ScopedAStatus generateChallenge();
    ndk::ScopedAStatus revokeChallenge(int64_t challenge);
    ndk::ScopedAStatus enroll(const aidl::android::hardware::keymaster::HardwareAuthToken& hat,
                              std::shared_ptr<OperationCancellation> cancellation,
                              std::shared_ptr<ICancellationSignal>* out);
    ndk::ScopedAStatus authenticate(int64_t operationId, uint64_t contextRevision,
                                    std::shared_ptr<OperationCancellation> cancellation,
                                    std::shared_ptr<ICancellationSignal>* out);
    ndk::ScopedAStatus detectInteraction(std::shared_ptr<OperationCancellation> cancellation,
                                         std::shared_ptr<ICancellationSignal>* out);
    ndk::ScopedAStatus enumerateEnrollments();
    ndk::ScopedAStatus removeEnrollments(const std::vector<int32_t>& enrollmentIds);
    ndk::ScopedAStatus getAuthenticatorId();
    ndk::ScopedAStatus invalidateAuthenticatorId();
    ndk::ScopedAStatus resetLockout(
            const aidl::android::hardware::keymaster::HardwareAuthToken& hat);
    ndk::ScopedAStatus close();
    ndk::ScopedAStatus onPointerDown(int32_t pointerId, int32_t x, int32_t y, float minor,
                                     float major);
    ndk::ScopedAStatus onPointerUp(int32_t pointerId);
    ndk::ScopedAStatus onUiReady();
    ndk::ScopedAStatus authenticateWithContext(
            int64_t operationId,
            const aidl::android::hardware::biometrics::common::OperationContext& context,
            uint64_t contextRevision,
            std::shared_ptr<OperationCancellation> cancellation,
            std::shared_ptr<ICancellationSignal>* out);
    ndk::ScopedAStatus enrollWithContext(
            const aidl::android::hardware::keymaster::HardwareAuthToken& hat,
            const aidl::android::hardware::biometrics::common::OperationContext& context,
            std::shared_ptr<OperationCancellation> cancellation,
            std::shared_ptr<ICancellationSignal>* out);
    ndk::ScopedAStatus detectInteractionWithContext(
            const aidl::android::hardware::biometrics::common::OperationContext& context,
            std::shared_ptr<OperationCancellation> cancellation,
            std::shared_ptr<ICancellationSignal>* out);
    ndk::ScopedAStatus onContextChanged(
            const aidl::android::hardware::biometrics::common::OperationContext& context);
    ndk::ScopedAStatus onPointerCancelWithContext(
            const aidl::android::hardware::biometrics::fingerprint::PointerContext& context);
    ndk::ScopedAStatus setIgnoreDisplayTouches(bool shouldIgnore);

  private:
    enum class SetupGate { Held, Released };
    enum class OperationPhase { Inactive, Running, EnrollmentCommit, Canceling };

    // False once closed, or when the HAL has no core to run an operation on.
    bool isUsable() const;
    void startLockoutTimer();
    std::shared_ptr<ICancellationSignal> makeCancellationSignal(
            uint64_t generation, std::shared_ptr<OperationCancellation> cancellation);
    static std::shared_ptr<ICancellationSignal> makeInertCancellationSignal();

    // Opens a new operation generation; results of an older one are dropped.
    bool beginOperation(std::shared_ptr<OperationCancellation> cancellation);

    // Called with mNotificationMutex held. Retires the operation's signal.
    void finishOperation();
    void finishCanceledOperation(uint64_t generation, CleanupResult cleanup);
    void cancelOperation(uint64_t generation);
    bool hasActiveOperation() const;
    bool reportLockout();
    void wakeLockoutTimer();
    void lockoutTimerLoop();
    void stopLockoutTimer();
    void beginClientOperation(OpticalInputPolicy policy, uint64_t contextRevision = 0);
    ndk::ScopedAStatus authenticateInternal(int64_t operationId, OpticalInputPolicy policy,
                                            uint64_t contextRevision,
                                            std::shared_ptr<OperationCancellation> cancellation,
                                            std::shared_ptr<ICancellationSignal>* out);
    bool notify(const FingerprintMsg& message);
    void emit(SessionEvent event);
    void emitClosingEvent();
    void dispatchTouch(bool down, int32_t pointerId);

    // Arms operation reporting: HBP's screen-on bit or native fp_enable.
    int setTouchReport(bool enable);
    void abortTaOperation();
    ndk::ScopedAStatus failOperationSetup(const char* operation, int ret,
                                          std::shared_ptr<ICancellationSignal>* out,
                                          SetupGate gate = SetupGate::Held, bool canceled = false);

    // Arms touch reporting, lets the touch worker run and hands out the signal.
    ndk::ScopedAStatus completeOperationSetup(const char* operation,
                                              std::chrono::steady_clock::time_point setupStart,
                                              std::shared_ptr<OperationCancellation> cancellation,
                                              std::shared_ptr<ICancellationSignal>* out);

    // Binds this session's user database in the TA. One TA is shared by every
    // user's session, so init claims exclusive ownership before binding.
    int bindGroup();

    OplusHardwareContext* mContext = nullptr;
    int32_t mUserId = 0;
    std::mutex mEventSinkMutex;
    SessionEventSink mEventSink;
    LockoutTracker mLockout;

    // Serializes setup and metadata TA work. Interrupting input controls use
    // the short publication lock instead, so they cannot wait behind QSEE.
    // Worker/input notifications never take it: setup/close may be waiting for
    // that same work to finish.
    std::mutex mApiMutex;

    // Serializes cancellation publication against close sealing the backend.
    // It is released before either path waits for native cleanup.
    std::mutex mCancelPublicationMutex;
    mutable std::mutex mNotificationMutex;
    uint64_t mNextOperationId = 0;
    std::atomic<uint64_t> mActiveOperationId{0};
    std::shared_ptr<OperationCancellation> mCancellation;
    std::mutex mLockoutTimerMutex;
    std::condition_variable mLockoutTimerCond;
    std::thread mLockoutTimer;
    uint64_t mLockoutTimerRevision = 0;
    bool mStopLockoutTimer = false;

    // Only TA-generated values are admitted. Trusted expiry and support for
    // concurrent challenges remain the TA's responsibility.
    std::set<int64_t> mChallenges;
    int64_t mAuthenticatorId = 0;
    bool mInitialized = false;

    // Sealed is admission closure, not facade Closed/hardware replaceability.
    std::atomic<bool> mSealed{false};

    // Canceling retains the active generation until native cleanup completes;
    // late results from it are rejected while a successor remains blocked.
    OperationPhase mOperationPhase = OperationPhase::Inactive;  // mNotificationMutex
};

}  // namespace fingerprint
}  // namespace android
