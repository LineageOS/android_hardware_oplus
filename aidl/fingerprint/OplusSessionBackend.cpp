/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "OplusSessionBackend.h"

#include "AuthToken.h"
#include "Device.h"
#include "FingerprintCommon.h"
#include "FingerprintConfig.h"
#include "FingerprintEngine.h"
#include "OperationWatchdog.h"
#include "OplusHardwareContext.h"
#include "PerfTrace.h"
#include "Utils.h"

#include <aidl/android/hardware/biometrics/common/BnCancellationSignal.h>
#include <aidl/android/hardware/biometrics/common/DisplayState.h>

#include <android-base/logging.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <fstream>
#include <functional>
#include <optional>
#include <string>
#include <utility>

using aidl::android::hardware::biometrics::common::DisplayState;
using aidl::android::hardware::biometrics::fingerprint::AcquiredInfo;
using aidl::android::hardware::biometrics::fingerprint::Error;
using aidl::android::hardware::keymaster::HardwareAuthToken;

namespace android {
namespace fingerprint {

namespace {
// Per-user directory the TA keeps the fingerprint data in. The framework keeps
// one active session per sensor, so a session binds this once when created.
std::string userDataPath(int32_t userId) {
    return "/data/vendor_de/" + std::to_string(userId) + "/fpdata";
}

// The display driver exposes the panel's fingerprint type in this node. Bit 4
// selects the local-HBM UI_READY timing: local-HBM panels post UI_READY when
// the prompt overlay is configured, while global-HBM panels post it when the
// pressed icon and whole-panel HBM turn on at touch time.
constexpr char kFpTypePath[] = "/sys/kernel/oplus_display/fp_type";
constexpr unsigned int kLocalHbmBit = 1u << 4;

bool panelUsesLocalHbm() {
    static std::mutex mutex;
    static std::optional<bool> classification;
    static bool warned = false;
    std::lock_guard lock(mutex);
    if (!classification) {
        OperationWatchdog::Scope deadline(
                "OplusSessionBackend: panel classification exceeded 30 seconds");
        std::ifstream file(kFpTypePath);
        unsigned int fpType = 0;
        if (!(file >> fpType)) {
            if (!warned) {
                LOG(WARNING) << "cannot read " << kFpTypePath << "; assuming global HBM timing";
                warned = true;
            }
            return false;
        }
        const bool local = (fpType & kLocalHbmBit) != 0;
        LOG(INFO) << "fingerprint: panel fp_type=" << fpType << " (" << (local ? "local" : "global")
                  << " HBM)";
        classification = local;
    }
    return *classification;
}

// Backend-owned cancellation token. The callback carries the operation
// generation, so a late cancel cannot cancel a successor operation.
class BackendCancellationSignal final
    : public aidl::android::hardware::biometrics::common::BnCancellationSignal {
  public:
    explicit BackendCancellationSignal(std::function<void()> onCancel)
        : mOnCancel(std::move(onCancel)) {}

    ndk::ScopedAStatus cancel() override {
        if (!mCancelled.exchange(true) && mOnCancel) {
            mOnCancel();
        }
        return ndk::ScopedAStatus::ok();
    }

  private:
    std::function<void()> mOnCancel;
    std::atomic<bool> mCancelled{false};
};

// Reuse across operations follows panel/display policy. The first READY for
// the current operation may precede native DOWN on either panel type.
OpticalInputPolicy authenticationPolicy(DisplayState state) {
    switch (state) {
        case DisplayState::NO_UI:
        case DisplayState::AOD:
            return {.mode = WorkMode::Authenticate,
                    .reusePanelReady = false,
                    .allowWakeRelease = true};
        case DisplayState::LOCKSCREEN:
        case DisplayState::SCREENSAVER:
            return {.mode = WorkMode::Authenticate,
                    .reusePanelReady = panelUsesLocalHbm(),
                    .allowWakeRelease = false};
        case DisplayState::UNKNOWN: {
            // Legacy callers lack context; retain their tested wake fallback.
            const bool reuse = panelUsesLocalHbm();
            return {.mode = WorkMode::Authenticate,
                    .reusePanelReady = reuse,
                    .allowWakeRelease = !reuse};
        }
        default:
            // Preserve the current fallback for unrecognized enum values.
            return {.mode = WorkMode::Authenticate,
                    .reusePanelReady = false,
                    .allowWakeRelease = true};
    }
}

}  // namespace

OplusSessionBackend::OplusSessionBackend(OplusHardwareContext* context, int32_t sensorId,
                                         int32_t userId)
    : mContext(context), mUserId(userId), mLockout(sensorId, userId, userDataPath(userId)) {}

OplusSessionBackend::~OplusSessionBackend() {
    close();
}

int OplusSessionBackend::init() {
    OperationWatchdog::Scope deadline(
            "OplusSessionBackend: session initialization exceeded 30 seconds");
    if (mInitialized) {
        return mSealed ? -1 : 0;
    }
    if (mContext == nullptr || !mContext->healthy() || mContext->core() == nullptr || mUserId < 0 ||
        !mContext->claimSession(this)) {
        return -1;
    }
    // A failed group bind must not publish a session attached to another user.
    mContext->beginOperationSetup();
    const int ret = bindGroup();
    mContext->endOperationSetup();
    if (ret != 0) {
        LOG(ERROR) << "OplusSessionBackend: cannot bind the database for user " << mUserId << ": "
                   << ret;
        mContext->releaseSession(this);
        return ret;
    }
    if (mContext->notify() != nullptr) {
        mContext->notify()->setNotify(
                [this](const FingerprintMsg& message) { return notify(message); });
    }
    mInitialized = true;
    return 0;
}

bool OplusSessionBackend::activate(SessionEventSink sink) {
    std::lock_guard apiLock(mApiMutex);
    if (!isUsable()) return false;
    {
        std::lock_guard lock(mEventSinkMutex);
        mEventSink = std::move(sink);
    }
    startLockoutTimer();
    return true;
}

uint64_t OplusSessionBackend::authenticationContextRevision() const {
    return mContext != nullptr ? mContext->authenticationContextRevision() : 0;
}

void OplusSessionBackend::startLockoutTimer() {
    if (!mLockoutTimer.joinable()) {
        mLockoutTimer = std::thread(&OplusSessionBackend::lockoutTimerLoop, this);
    }
}

std::shared_ptr<OplusSessionBackend::ICancellationSignal>
OplusSessionBackend::makeCancellationSignal(uint64_t generation,
                                            std::shared_ptr<OperationCancellation> cancellation) {
    std::weak_ptr<OplusSessionBackend> weak = weak_from_this();
    return ndk::SharedRefBase::make<BackendCancellationSignal>([weak, generation, cancellation]() {
        cancellation->request();
        if (auto session = weak.lock()) {
            session->cancelOperation(generation);
        }
    });
}

bool OplusSessionBackend::isUsable() const {
    return !mSealed && mContext != nullptr && mContext->core() != nullptr &&
           mContext->ownsSession(this) && mContext->healthy();
}

bool OplusSessionBackend::hasActiveOperation() const {
    std::lock_guard lock(mNotificationMutex);
    return mActiveOperationId.load() != 0 && mOperationPhase != OperationPhase::Inactive;
}

void OplusSessionBackend::emit(SessionEvent event) {
    std::lock_guard lock(mEventSinkMutex);
    if (mEventSink != nullptr && !mSealed.load()) mEventSink(std::move(event));
}

void OplusSessionBackend::emitClosingEvent() {
    std::lock_guard lock(mEventSinkMutex);
    if (mEventSink != nullptr) {
        SessionEvent event = {.type = SessionEvent::Type::SessionClosed};
        mEventSink(std::move(event));
    }
}

// For a client that has already ended: its later cancel must not abort the
// operation that follows it.
std::shared_ptr<OplusSessionBackend::ICancellationSignal>
OplusSessionBackend::makeInertCancellationSignal() {
    return ndk::SharedRefBase::make<BackendCancellationSignal>([] {});
}

bool OplusSessionBackend::beginOperation(std::shared_ptr<OperationCancellation> cancellation) {
    {
        std::lock_guard<std::mutex> lock(mNotificationMutex);
        if (mSealed || mActiveOperationId.load() != 0 || cancellation == nullptr ||
            cancellation->requested()) {
            return false;
        }
        if (++mNextOperationId == 0) {
            ++mNextOperationId;
        }
        mActiveOperationId = mNextOperationId;
        mOperationPhase = OperationPhase::Running;
        mCancellation = cancellation;
    }
    mContext->setOperationCancellation(std::move(cancellation));
    mContext->perf().clearSetup();
    return true;
}

void OplusSessionBackend::finishOperation() {
    mActiveOperationId = 0;
    mCancellation.reset();
    mOperationPhase = OperationPhase::Inactive;
}

void OplusSessionBackend::beginClientOperation(OpticalInputPolicy policy,
                                               uint64_t contextRevision) {
    // Framework ignore policy belongs to the session, not to this operation.
    mContext->beginClientOperationSetup(policy, contextRevision);
}

void OplusSessionBackend::cancelOperation(uint64_t generation) {
    OperationWatchdog::Scope deadline("OplusSessionBackend: cancellation exceeded 30 seconds");
    std::lock_guard publicationLock(mCancelPublicationMutex);
    {
        std::lock_guard<std::mutex> notifyLock(mNotificationMutex);
        if (mSealed || generation == 0 || mActiveOperationId != generation || mContext == nullptr ||
            mContext->core() == nullptr) {
            return;
        }
        // A final, validated sample has admitted the irreversible SaveTemplate
        // transaction. V1/V2 acknowledge a successful save before tail Finish;
        // cancellation cannot turn that committed template into an orphan.
        if (mOperationPhase == OperationPhase::EnrollmentCommit ||
            mOperationPhase == OperationPhase::Canceling) {
            return;
        }
        // Keep this generation active until the native worker has sent TA
        // Cancel and disarmed touch reporting. A successor must not mistake
        // the early Binder cancellation request for completed cleanup.
        mOperationPhase = OperationPhase::Canceling;
    }
    // The native worker owns TA Cancel and disarms reporting. Publish the
    // framework cancellation only after that cleanup, without blocking Binder.
    std::weak_ptr<OplusSessionBackend> weak = weak_from_this();
    if (mContext->common() != nullptr) mContext->common()->cancelUiready();
    mContext->disableUireadyReuse();
    mContext->requestCancel([weak, generation](CleanupResult cleanup) {
        if (auto session = weak.lock()) {
            session->finishCanceledOperation(generation, cleanup);
        }
    });
}

void OplusSessionBackend::finishCanceledOperation(uint64_t generation, CleanupResult cleanup) {
    mContext->requireCleanHardware("cancellation completion", cleanup);
    bool notify = false;
    {
        std::lock_guard lock(mNotificationMutex);
        if (!mSealed && mActiveOperationId == generation &&
            mOperationPhase == OperationPhase::Canceling) {
            finishOperation();
            notify = true;
        }
    }
    if (notify) {
        emit(SessionEvent{.type = SessionEvent::Type::Error, .error = Error::CANCELED});
    }
}

// Caller holds mNotificationMutex. Expiry and its notification are serialized
// with reset/close, so a timer cannot clear a newer lockout or notify a closed
// session.
bool OplusSessionBackend::reportLockout() {
    const auto state = mLockout.query();
    if (state.expired) {
        emit(SessionEvent{.type = SessionEvent::Type::LockoutCleared});
    }
    if (state.mode == LockoutMode::None) {
        return false;
    }
    finishOperation();
    if (state.mode == LockoutMode::Timed) {
        const auto duration = static_cast<int64_t>((state.remainingUs + 999) / 1000);
        emit(SessionEvent{.type = SessionEvent::Type::LockoutTimed, .value = duration});
    } else if (state.mode == LockoutMode::Permanent) {
        emit(SessionEvent{.type = SessionEvent::Type::LockoutPermanent});
    } else {
        emit(SessionEvent{.type = SessionEvent::Type::Error, .error = Error::UNABLE_TO_PROCESS});
    }
    wakeLockoutTimer();
    return true;
}

void OplusSessionBackend::wakeLockoutTimer() {
    {
        std::lock_guard<std::mutex> lock(mLockoutTimerMutex);
        ++mLockoutTimerRevision;
    }
    mLockoutTimerCond.notify_all();
}

void OplusSessionBackend::lockoutTimerLoop() {
    for (;;) {
        uint64_t revision;
        {
            std::lock_guard<std::mutex> lock(mLockoutTimerMutex);
            if (mStopLockoutTimer) {
                return;
            }
            revision = mLockoutTimerRevision;
        }
        LockoutInfo state;
        {
            std::lock_guard<std::mutex> lock(mNotificationMutex);
            if (mSealed) {
                return;
            }
            state = mLockout.query();
            if (state.expired) {
                emit(SessionEvent{.type = SessionEvent::Type::LockoutCleared});
            }
        }
        std::unique_lock<std::mutex> lock(mLockoutTimerMutex);
        const auto changed = [this, revision] {
            return mStopLockoutTimer || mLockoutTimerRevision != revision;
        };
        if (state.mode == LockoutMode::Timed) {
            // Recheck boot time after suspend; a steady-clock wait alone would
            // incorrectly extend the cooldown by time spent asleep.
            const auto delay =
                    std::chrono::microseconds(std::min<uint64_t>(state.remainingUs, 250'000));
            mLockoutTimerCond.wait_for(lock, delay, changed);
        } else {
            mLockoutTimerCond.wait(lock, changed);
        }
    }
}

void OplusSessionBackend::stopLockoutTimer() {
    {
        std::lock_guard<std::mutex> lock(mLockoutTimerMutex);
        mStopLockoutTimer = true;
    }
    mLockoutTimerCond.notify_all();
    if (mLockoutTimer.joinable()) {
        mLockoutTimer.join();
    }
}

bool OplusSessionBackend::notify(const FingerprintMsg& message) {
    OperationWatchdog::Scope deadline("OplusSessionBackend: result handling exceeded 30 seconds");
    std::lock_guard<std::mutex> lock(mNotificationMutex);
    if (mSealed || mOperationPhase == OperationPhase::Inactive || mActiveOperationId == 0) {
        return false;
    }
    if (mOperationPhase == OperationPhase::Canceling) return false;
    // The public relay may already be canceled while its backend signal is
    // still being attached. Preserve the generation for cleanup, but admit no
    // pre-commit result or save after that request. An admitted save still wins.
    if (mOperationPhase == OperationPhase::Running && mCancellation != nullptr &&
        mCancellation->requested()) {
        return false;
    }
    if (message.type == FingerprintMsg::Type::BeginEnrollmentCommit) {
        if (mOperationPhase != OperationPhase::Running) return false;
        mOperationPhase = OperationPhase::EnrollmentCommit;
        return true;
    }
    if (message.type == FingerprintMsg::Type::InputLost) {
        // The reader remains in the drain boundary until this handler returns.
        // Setup owns its post-cleanup error; a committed save must not be undone.
        if (mOperationPhase == OperationPhase::EnrollmentCommit ||
            !mContext->prepareInputLossNotification()) {
            return false;
        }
    }
    switch (message.type) {
        case FingerprintMsg::Type::Acquired: {
            const WorkMode mode = mContext != nullptr && mContext->core() != nullptr
                                          ? mContext->core()->getWorkMode()
                                          : WorkMode::Idle;
            if (message.acquiredInfo != AcquiredInfo::UNKNOWN &&
                (!message.enrollmentOnly || mode == WorkMode::Enroll)) {
                emit(SessionEvent{.type = SessionEvent::Type::Acquired,
                                  .acquiredInfo = message.acquiredInfo,
                                  .vendorCode = message.vendorCode});
            }
            break;
        }
        case FingerprintMsg::Type::EnrollmentProgress:
            if (message.remaining == 0) {
                finishOperation();
                setTouchReport(false);
            }
            emit(SessionEvent{.type = SessionEvent::Type::EnrollmentProgress,
                              .remaining = message.remaining,
                              .fid = message.fid});
            break;
        case FingerprintMsg::Type::Authenticated:
            if (message.fid != 0) {
                finishOperation();
                if (mLockout.clearFailedAttempts(
                            LockoutTracker::ResetReason::AuthenticationSucceeded)) {
                    emit(SessionEvent{.type = SessionEvent::Type::AuthenticationSucceeded,
                                      .fid = message.fid,
                                      .token = message.token});
                } else {
                    mContext->core()->setWorkMode(WorkMode::Idle);
                    mContext->requestCancel();
                    emit(SessionEvent{.type = SessionEvent::Type::Error,
                                      .error = Error::UNABLE_TO_PROCESS});
                }
                setTouchReport(false);
            } else {
                const auto state = mLockout.recordFailedAttempt();
                if (state.mode == LockoutMode::None) {
                    emit(SessionEvent{.type = SessionEvent::Type::AuthenticationFailed});
                } else {
                    mContext->core()->setWorkMode(WorkMode::Idle);
                    mContext->requestCancel();
                    setTouchReport(false);
                    reportLockout();
                }
            }
            break;
        case FingerprintMsg::Type::InteractionDetected:
            finishOperation();
            setTouchReport(false);
            emit(SessionEvent{.type = SessionEvent::Type::InteractionDetected});
            break;
        case FingerprintMsg::Type::Error:
            // Cancellation completion is owned by the cleanup batch. A press
            // may notice the request earlier; it must not acknowledge it twice.
            if (message.error != Error::CANCELED) {
                finishOperation();
                setTouchReport(false);
                emit(SessionEvent{.type = SessionEvent::Type::Error, .error = message.error});
            }
            break;
        case FingerprintMsg::Type::InputLost:
            finishOperation();
            setTouchReport(false);
            emit(SessionEvent{.type = SessionEvent::Type::Error,
                              .error = Error::UNABLE_TO_PROCESS});
            break;
        default:
            break;
    }
    return true;
}

void OplusSessionBackend::dispatchTouch(bool down, int32_t pointerId) {
    if (mContext == nullptr || mContext->core() == nullptr) {
        return;
    }
    if (down) {
        mContext->postTouchDown(TouchSource::Pointer, pointerId);
    } else {
        mContext->postTouchUp(TouchSource::Pointer, pointerId);
    }
}

// Drops the work mode, so touches arriving afterwards do nothing, then aborts
// any operation still open in the TA and wakes a capture waiting for the UI.
void OplusSessionBackend::abortTaOperation() {
    if (mContext->core() != nullptr) mContext->core()->setWorkMode(WorkMode::Idle);
    if (mContext->common() != nullptr) {
        mContext->common()->cancelUiready();
    }
    mContext->requestCancel();
    mContext->disableUireadyReuse();
    setTouchReport(false);
}

int OplusSessionBackend::setTouchReport(bool enable) {
    if (mContext == nullptr || mContext->device() == nullptr) {
        return -1;
    }
    const int ret = mContext->device()->setTpReportEnabled(enable);
    if (ret != 0) {
        LOG(WARNING) << "OplusSessionBackend: cannot " << (enable ? "arm" : "disarm")
                     << " fingerprint reporting: " << ret;
        // Disarm is idempotent. Stop admission immediately and retry it in the
        // native cleanup batch, after any synchronous TA owner has returned.
        if (!enable) mContext->requestCancel();
    }
    return ret;
}

ndk::ScopedAStatus OplusSessionBackend::failOperationSetup(
        const char* operation, int ret, std::shared_ptr<ICancellationSignal>* out, SetupGate gate,
        bool canceled) {
    LOG(ERROR) << "OplusSessionBackend: " << operation << " setup failed: " << ret;
    bool notifyFailure;
    {
        std::lock_guard<std::mutex> notifyLock(mNotificationMutex);
        notifyFailure = mOperationPhase != OperationPhase::Inactive && mActiveOperationId != 0;
        // The public relay may have been canceled before its target exists.
        // Decide its single terminal outcome here, before retiring the token.
        canceled = canceled || (mOperationPhase == OperationPhase::Running &&
                                mCancellation != nullptr && mCancellation->requested());
        mOperationPhase = OperationPhase::Canceling;
    }
    abortTaOperation();
    if (gate == SetupGate::Held) mContext->endOperationSetup();
    mContext->waitForWorkIdle();
    {
        std::lock_guard notifyLock(mNotificationMutex);
        finishOperation();
    }
    if (notifyFailure || canceled) {
        const bool expired = ret == kTaEnrollTimeout;
        emit(SessionEvent{
                .type = SessionEvent::Type::Error,
                .error = canceled ? Error::CANCELED
                                  : (expired ? Error::TIMEOUT : Error::UNABLE_TO_PROCESS)});
    }
    if (out != nullptr) {
        *out = makeInertCancellationSignal();
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus OplusSessionBackend::completeOperationSetup(
        const char* operation, std::chrono::steady_clock::time_point setupStart,
        std::shared_ptr<OperationCancellation> cancellation,
        std::shared_ptr<ICancellationSignal>* out) {
    if (cancellation == nullptr || cancellation->requested()) {
        return failOperationSetup(operation, -ECANCELED, out, SetupGate::Held, true);
    }
    const int touchRet = setTouchReport(true);
    if (touchRet != 0) {
        return failOperationSetup(operation, touchRet, out);
    }
    if (cancellation->requested()) {
        return failOperationSetup(operation, -ECANCELED, out, SetupGate::Held, true);
    }
    if (!mContext->endOperationSetup()) {
        return failOperationSetup("input event loss", -1, out, SetupGate::Released);
    }
    mContext->perf().recordSetup(operation, PerfTrace::elapsedUs(setupStart));
    if (out != nullptr) {
        *out = makeCancellationSignal(mActiveOperationId.load(), std::move(cancellation));
    }
    return ndk::ScopedAStatus::ok();
}

int OplusSessionBackend::bindGroup() {
    if (mContext == nullptr || mContext->core() == nullptr) {
        return -1;
    }
    return mContext->core()->setActiveGroup(static_cast<uint32_t>(mUserId),
                                            userDataPath(mUserId).c_str());
}

ndk::ScopedAStatus OplusSessionBackend::generateChallenge() {
    OperationWatchdog::Scope deadline(
            "OplusSessionBackend: challenge generation exceeded 30 seconds");
    std::lock_guard<std::mutex> lock(mApiMutex);
    if (!isUsable()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    if (hasActiveOperation()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    mContext->beginOperationSetup();
    mContext->core()->setWorkMode(WorkMode::Idle);
    uint64_t challenge = 0;
    const int ret = mContext->core()->preEnroll(&challenge);
    mContext->endOperationSetup();
    if (ret != 0) {
        LOG(ERROR) << "OplusSessionBackend: challenge generation failed: " << ret;
        return ndk::ScopedAStatus::fromStatus(STATUS_FAILED_TRANSACTION);
    }
    // All three stock services ask the TA on every call. Keep the returned
    // trusted value rather than inventing a host challenge or a cache lifetime.
    // The AIDL field is signed, but the TA treats these 64 bits as opaque; keep
    // the same two's-complement bit pattern used by the stock services.
    const auto value = Utils::toAidlOpaqueId(challenge);
    mChallenges.insert(value);
    emit(SessionEvent{.type = SessionEvent::Type::ChallengeGenerated, .value = value});
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus OplusSessionBackend::revokeChallenge(int64_t challenge) {
    OperationWatchdog::Scope deadline(
            "OplusSessionBackend: challenge revocation exceeded 30 seconds");
    std::lock_guard<std::mutex> lock(mApiMutex);
    if (!isUsable()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    if (hasActiveOperation()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    // The recovered PostEnroll command has no challenge argument. Calling it
    // while another client still holds a challenge could revoke that client's
    // TA state too. Enforce selective revocation locally and close the trusted
    // transaction only after the final live host reference is revoked.
    if (mChallenges.contains(challenge) && mChallenges.size() == 1) {
        mContext->beginOperationSetup();
        mContext->core()->setWorkMode(WorkMode::Idle);
        const int ret = mContext->core()->postEnroll();
        mContext->endOperationSetup();
        if (ret != 0) {
            LOG(ERROR) << "OplusSessionBackend: challenge revocation failed: " << ret;
            return ndk::ScopedAStatus::fromStatus(STATUS_FAILED_TRANSACTION);
        }
    }
    mChallenges.erase(challenge);
    // AIDL also requires acknowledgement for an unknown challenge; do not
    // revoke the current TA transaction merely because the old ID was passed.
    emit(SessionEvent{.type = SessionEvent::Type::ChallengeRevoked, .value = challenge});
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus OplusSessionBackend::enroll(const HardwareAuthToken& hat,
                                               std::shared_ptr<OperationCancellation> cancellation,
                                               std::shared_ptr<ICancellationSignal>* out) {
    OperationWatchdog::Scope deadline("OplusSessionBackend: enrollment setup exceeded 30 seconds");
    std::lock_guard<std::mutex> lock(mApiMutex);
    if (!isUsable()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    if (hasActiveOperation()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    FingerprintEngine* core = mContext->core();
    const auto setupStart = std::chrono::steady_clock::now();
    // Enrollment's prompt is already visible and the panel can post UI_READY
    // just before native DOWN. Keep that latch so touch admission does not
    // discard the readiness event before the worker consumes it.
    beginClientOperation(
            {.mode = WorkMode::Enroll, .reusePanelReady = true, .allowWakeRelease = false});
    if (!beginOperation(cancellation)) {
        return failOperationSetup("enroll cancellation", -ECANCELED, out, SetupGate::Held, true);
    }
    core->setWorkMode(WorkMode::Idle);
    if (!mChallenges.contains(hat.challenge) || hat.mac.size() != kAuthTokenMacSize) {
        return failOperationSetup("enroll token", -1, out);
    }
    // Forward the original TA challenge and credential token. Do not replace
    // them with a newly generated challenge while opening enrollment.
    const int ret = core->enroll(toTaAuthToken(hat), static_cast<uint32_t>(mUserId));
    if (ret != 0) {
        if (ret == kTaEnrollTimeout) {
            mChallenges.erase(hat.challenge);
        }
        return failOperationSetup("enroll", ret, out);
    }
    core->setWorkMode(WorkMode::Enroll);
    return completeOperationSetup("enroll", setupStart, std::move(cancellation), out);
}

ndk::ScopedAStatus OplusSessionBackend::authenticate(
        int64_t operationId, uint64_t contextRevision,
        std::shared_ptr<OperationCancellation> cancellation,
        std::shared_ptr<ICancellationSignal>* out) {
    return authenticateInternal(operationId, authenticationPolicy(DisplayState::UNKNOWN),
                                contextRevision, std::move(cancellation), out);
}

ndk::ScopedAStatus OplusSessionBackend::authenticateInternal(
        int64_t operationId, OpticalInputPolicy policy, uint64_t contextRevision,
        std::shared_ptr<OperationCancellation> cancellation,
        std::shared_ptr<ICancellationSignal>* out) {
    OperationWatchdog::Scope deadline(
            "OplusSessionBackend: authentication setup exceeded 30 seconds");
    std::lock_guard<std::mutex> lock(mApiMutex);
    if (!isUsable()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    if (hasActiveOperation()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    FingerprintEngine* core = mContext->core();
    const auto setupStart = std::chrono::steady_clock::now();
    // Select the UI-ready mode before waiting for the previous worker, so this
    // operation's UI_READY is not dropped while the old AuthenticateFinish is
    // still unwinding.
    beginClientOperation(policy, contextRevision);
    bool lockedOut;
    {
        std::lock_guard<std::mutex> notifyLock(mNotificationMutex);
        lockedOut = reportLockout();
    }
    // Finish the local lockout decision before changing input admission.
    if (lockedOut) {
        core->setWorkMode(WorkMode::Idle);
        mContext->disableUireadyReuse();
        setTouchReport(false);
        mContext->endOperationSetup();
        if (out != nullptr) *out = makeInertCancellationSignal();
        return ndk::ScopedAStatus::ok();
    }
    if (!beginOperation(cancellation)) {
        return failOperationSetup("authenticate cancellation", -ECANCELED, out, SetupGate::Held,
                                  true);
    }
    core->setWorkMode(WorkMode::Idle);
    int ret =
            core->authenticate(static_cast<uint64_t>(operationId), static_cast<uint32_t>(mUserId));
    if (ret != 0) {
        LOG(WARNING) << "OplusSessionBackend: cannot open the authenticate session: " << ret
                     << ", cancelling and retrying";
        mContext->requireCleanHardware("authenticate reopen", mContext->cleanupHardware());
        ret = core->authenticate(static_cast<uint64_t>(operationId),
                                 static_cast<uint32_t>(mUserId));
    }
    if (ret != 0) {
        return failOperationSetup("authenticate", ret, out);
    }
    core->setWorkMode(WorkMode::Authenticate);
    // Pre-arm is an optimization: its explicit touch-time retry remains valid
    // because the Authenticate command above already opened the TA session.
    const int prearmRet = core->prepareAuthenticate();
    if (prearmRet != 0) {
        LOG(WARNING) << "OplusSessionBackend: pre-arm failed, touch will retry: " << prearmRet;
    }
    return completeOperationSetup("auth", setupStart, std::move(cancellation), out);
}

ndk::ScopedAStatus OplusSessionBackend::detectInteraction(
        std::shared_ptr<OperationCancellation> cancellation,
        std::shared_ptr<ICancellationSignal>* out) {
    OperationWatchdog::Scope deadline("OplusSessionBackend: interaction setup exceeded 30 seconds");
    std::lock_guard<std::mutex> lock(mApiMutex);
    if (!isUsable()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    if (hasActiveOperation()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    // No TA command here: the group was bound when the session was created and
    // the detect path only arms the work mode and screen-on touch reporting.
    const auto setupStart = std::chrono::steady_clock::now();
    beginClientOperation(
            {.mode = WorkMode::Detect, .reusePanelReady = false, .allowWakeRelease = false});
    if (!beginOperation(cancellation)) {
        return failOperationSetup("detect cancellation", -ECANCELED, out, SetupGate::Held, true);
    }
    mContext->core()->setWorkMode(WorkMode::Detect);
    return completeOperationSetup("detect", setupStart, std::move(cancellation), out);
}

ndk::ScopedAStatus OplusSessionBackend::enumerateEnrollments() {
    OperationWatchdog::Scope deadline("OplusSessionBackend: enumeration exceeded 30 seconds");
    std::lock_guard<std::mutex> lock(mApiMutex);
    if (!isUsable()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    if (hasActiveOperation()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    mContext->beginOperationSetup();
    std::vector<uint32_t> fingerIds;
    const int ret = mContext->core()->enumerate(&fingerIds);
    mContext->endOperationSetup();
    if (ret != 0) {
        LOG(ERROR) << "OplusSessionBackend: enumeration failed: " << ret;
        // This metadata client is not an ErrorConsumer. A transport status
        // reaches its RemoteException handler without reporting a false list.
        return ndk::ScopedAStatus::fromStatus(STATUS_FAILED_TRANSACTION);
    }
    std::vector<int32_t> ids;
    ids.reserve(fingerIds.size());
    for (uint32_t id : fingerIds) {
        if (id == 0 || id > static_cast<uint32_t>(INT32_MAX)) {
            LOG(ERROR) << "OplusSessionBackend: TA returned an enrollment ID outside AIDL "
                          "int32 range";
            // Enumeration has its own completion callback; a generic onError
            // is not a legal substitute for malformed metadata.
            return ndk::ScopedAStatus::fromStatus(STATUS_FAILED_TRANSACTION);
        }
        ids.push_back(static_cast<int32_t>(id));
    }
    emit(SessionEvent{.type = SessionEvent::Type::EnrollmentsEnumerated,
                      .enrollmentIds = std::move(ids)});
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus OplusSessionBackend::removeEnrollments(
        const std::vector<int32_t>& enrollmentIds) {
    OperationWatchdog::Scope deadline("OplusSessionBackend: removal exceeded 30 seconds");
    std::lock_guard<std::mutex> lock(mApiMutex);
    if (!isUsable()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    if (hasActiveOperation()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    if (std::any_of(enrollmentIds.begin(), enrollmentIds.end(),
                    [](int32_t id) { return id <= 0; })) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    mContext->beginOperationSetup();
    std::vector<uint32_t> before;
    if (mContext->core()->enumerate(&before) != 0) {
        mContext->endOperationSetup();
        return ndk::ScopedAStatus::fromStatus(STATUS_FAILED_TRANSACTION);
    }
    const std::set<uint32_t> original(before.begin(), before.end());
    const std::set<int32_t> requested(enrollmentIds.begin(), enrollmentIds.end());
    auto expected = original;
    for (int32_t id : requested) expected.erase(static_cast<uint32_t>(id));
    for (int32_t id : requested) {
        // Removing an already absent ID is idempotent; never use TA's special
        // fingerId=0 command or mutate unrelated templates.
        if (!original.contains(static_cast<uint32_t>(id))) continue;
        const int ret =
                mContext->core()->remove(static_cast<uint32_t>(mUserId), static_cast<uint32_t>(id));
        if (ret != 0) {
            LOG(ERROR) << "OplusSessionBackend: removal failed: " << ret;
            std::vector<uint32_t> after;
            if (mContext->core()->enumerate(&after) != 0) {
                mContext->hardwareUnavailable("removal left an uncertain template set");
            }
            const std::set<uint32_t> remaining(after.begin(), after.end());
            // Full state equality also catches collateral removals/additions.
            if (remaining == expected) break;
            if (remaining != original) {
                // The framework removal client cannot consume typed partial
                // success. Reconnect triggers its authoritative internal cleanup.
                mContext->hardwareUnavailable("removal partially changed trusted templates");
            }
            mContext->endOperationSetup();
            return ndk::ScopedAStatus::fromStatus(STATUS_FAILED_TRANSACTION);
        }
    }
    mContext->endOperationSetup();
    emit(SessionEvent{.type = SessionEvent::Type::EnrollmentsRemoved,
                      .enrollmentIds = enrollmentIds});
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus OplusSessionBackend::getAuthenticatorId() {
    OperationWatchdog::Scope deadline(
            "OplusSessionBackend: authenticator-ID query exceeded 30 seconds");
    std::lock_guard lock(mApiMutex);
    if (!isUsable()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    if (hasActiveOperation()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    mContext->beginOperationSetup();
    uint64_t id = 0;
    int ret = mContext->core()->getAuthenticatorId(&id);
    if (ret != 0) ret = mContext->core()->getAuthenticatorId(&id);
    mContext->endOperationSetup();
    if (ret != 0) {
        // Preserve legacy V1/V2 and prior OSS value-returning error behavior. This framework
        // metadata client cannot consume onError and only logs a failed transaction;
        // either would strand it. Zero here is compatibility behavior, not proof
        // that the trusted database is empty.
        LOG(ERROR) << "OplusSessionBackend: authenticator ID unavailable after retry: " << ret;
        id = 0;
    } else {
        mAuthenticatorId = Utils::toAidlOpaqueId(id);
    }
    emit(SessionEvent{.type = SessionEvent::Type::AuthenticatorIdRetrieved,
                      .value = Utils::toAidlOpaqueId(id)});
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus OplusSessionBackend::invalidateAuthenticatorId() {
    OperationWatchdog::Scope deadline(
            "OplusSessionBackend: authenticator-ID refresh exceeded 30 seconds");
    std::lock_guard lock(mApiMutex);
    if (!isUsable()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    if (hasActiveOperation()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    // Preserve the vendor's acknowledgement of the current trusted ID. Refresh
    // it so a fresh session does not echo an uninitialized or pre-enrollment
    // cache. Stock Oplus services do the same instead of implementing the
    // modern STRONG requirement to generate and persist a new random ID. This
    // is deliberate drop-in compatibility, not independent ID rotation; no
    // verified TA primitive is available for that, and inventing a host ID
    // would disagree with TA-signed HATs.
    mContext->beginOperationSetup();
    uint64_t id = 0;
    const int ret = mContext->core()->getAuthenticatorId(&id);
    mContext->endOperationSetup();
    if (ret == 0) {
        // Authenticator IDs are opaque TA-generated 64-bit values. Preserve
        // their bit pattern when crossing AIDL's signed int64 field.
        mAuthenticatorId = Utils::toAidlOpaqueId(id);
    } else {
        LOG(WARNING) << "OplusSessionBackend: invalidation ID refresh failed: " << ret;
    }
    emit(SessionEvent{.type = SessionEvent::Type::AuthenticatorIdInvalidated,
                      .value = mAuthenticatorId});
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus OplusSessionBackend::resetLockout(const HardwareAuthToken& /*hat*/) {
    OperationWatchdog::Scope deadline("OplusSessionBackend: lockout reset exceeded 30 seconds");
    std::lock_guard<std::mutex> lock(mApiMutex);
    if (!isUsable()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    if (hasActiveOperation()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    std::lock_guard<std::mutex> notifyLock(mNotificationMutex);
    // Retain stock's framework-triggered reset, also used by AOSP's legacy
    // HIDL-to-AIDL adapter. Stock Oplus services accept this path without the
    // modern STRONG HAT authenticity/freshness verification. The recovered TA
    // protocol has no standalone verifier, so this preserves drop-in
    // credential recovery but is not a claim of STRONG conformance. Do not
    // replace it with the virtual HAL's test-only token check or make permanent
    // lockout unresettable.
    if (mLockout.clearFailedAttempts(LockoutTracker::ResetReason::FrameworkRequest)) {
        emit(SessionEvent{.type = SessionEvent::Type::LockoutCleared});
    } else {
        emit(SessionEvent{.type = SessionEvent::Type::Error, .error = Error::UNABLE_TO_PROCESS});
    }
    wakeLockoutTimer();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus OplusSessionBackend::close() {
    OperationWatchdog::Scope deadline("OplusSessionBackend: close exceeded 30 seconds");
    std::lock_guard<std::mutex> lock(mApiMutex);
    std::unique_lock publicationLock(mCancelPublicationMutex);
    if (mSealed) {
        return ndk::ScopedAStatus::ok();
    }
    std::unique_lock notifyLock(mNotificationMutex);
    mSealed = true;
    finishOperation();
    // Internal notifications hold the slot lock while entering notify(). Let
    // them observe the seal before we drain work or detach that slot.
    notifyLock.unlock();
    publicationLock.unlock();
    if (!mInitialized) {
        return ndk::ScopedAStatus::ok();
    }
    stopLockoutTimer();
    // init() succeeded, so the context is there. The vendor posts the same
    // cancel before it reports the session closed; without it a user switch can
    // leave the next session's first command in a stale state.
    abortTaOperation();
    // Do not let the next session run while this one is still unwinding.
    mContext->waitForWorkIdle();
    if (mContext->notify() != nullptr) {
        // The worker has finished; detach it before the session closes.
        mContext->notify()->setNotify(nullptr);
    }
    if (!mChallenges.empty()) {
        const int revokeRet = mContext->core()->postEnroll();
        if (revokeRet != 0) {
            LOG(WARNING) << "OplusSessionBackend: could not close outstanding TA challenge state: "
                         << revokeRet;
            mContext->hardwareUnavailable("outstanding challenge could not be revoked");
        }
        mChallenges.clear();
    }
    mContext->releaseSession(this);
    // No shared context mutations may follow publication: the callback can
    // immediately create a replacement session for a different user.
    emitClosingEvent();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus OplusSessionBackend::onPointerDown(int32_t pointerId, int32_t /*x*/,
                                                      int32_t /*y*/, float /*minor*/,
                                                      float /*major*/) {
    OperationWatchdog::Scope deadline("OplusSessionBackend: pointer down exceeded 30 seconds");
    std::lock_guard lock(mCancelPublicationMutex);
    if (!isUsable()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    dispatchTouch(true, pointerId);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus OplusSessionBackend::onPointerUp(int32_t pointerId) {
    OperationWatchdog::Scope deadline("OplusSessionBackend: pointer up exceeded 30 seconds");
    std::lock_guard lock(mCancelPublicationMutex);
    if (!isUsable()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    dispatchTouch(false, pointerId);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus OplusSessionBackend::onUiReady() {
    OperationWatchdog::Scope deadline("OplusSessionBackend: UI-ready handling exceeded 30 seconds");
    std::lock_guard lock(mCancelPublicationMutex);
    if (!isUsable()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    // The framework reports that its overlay view is configured. Optical
    // capture is gated on the panel driver's UI_READY event instead, which is
    // the point where the pressed icon and HBM are actually scanning. Treating
    // the framework callback as equivalent starts the first capture before the
    // panel has settled.
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus OplusSessionBackend::authenticateWithContext(
        int64_t operationId,
        const aidl::android::hardware::biometrics::common::OperationContext& context,
        uint64_t contextRevision, std::shared_ptr<OperationCancellation> cancellation,
        std::shared_ptr<ICancellationSignal>* out) {
    // Native rearm compares the ingress revision under its admission lock;
    // this queued initial parcelable cannot overwrite a later context update.
    return authenticateInternal(operationId, authenticationPolicy(context.displayState),
                                contextRevision, std::move(cancellation), out);
}

ndk::ScopedAStatus OplusSessionBackend::enrollWithContext(
        const HardwareAuthToken& hat,
        const aidl::android::hardware::biometrics::common::OperationContext& /*context*/,
        std::shared_ptr<OperationCancellation> cancellation,
        std::shared_ptr<ICancellationSignal>* out) {
    return enroll(hat, std::move(cancellation), out);
}

ndk::ScopedAStatus OplusSessionBackend::detectInteractionWithContext(
        const aidl::android::hardware::biometrics::common::OperationContext& /*context*/,
        std::shared_ptr<OperationCancellation> cancellation,
        std::shared_ptr<ICancellationSignal>* out) {
    return detectInteraction(std::move(cancellation), out);
}

ndk::ScopedAStatus OplusSessionBackend::onContextChanged(
        const aidl::android::hardware::biometrics::common::OperationContext& context) {
    OperationWatchdog::Scope deadline(
            "OplusSessionBackend: display context update exceeded 30 seconds");
    std::lock_guard lock(mCancelPublicationMutex);
    if (!isUsable()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    // AOSP starts authentication while the display is dozing. If it reaches a
    // state whose overlay/HBM is usable before the finger arrives, update the
    // authentication reuse policy. Enrollment owns its prompt and keeps the
    // readiness policy chosen when its operation started.
    // UNKNOWN contributes no new display information; retain a known policy.
    if (context.displayState != DisplayState::UNKNOWN) {
        mContext->updateInputPolicy(authenticationPolicy(context.displayState));
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus OplusSessionBackend::onPointerCancelWithContext(
        const aidl::android::hardware::biometrics::fingerprint::PointerContext& context) {
    OperationWatchdog::Scope deadline(
            "OplusSessionBackend: pointer cancellation exceeded 30 seconds");
    std::lock_guard lock(mCancelPublicationMutex);
    if (!isUsable()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    dispatchTouch(false, context.pointerId);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus OplusSessionBackend::setIgnoreDisplayTouches(bool shouldIgnore) {
    OperationWatchdog::Scope deadline(
            "OplusSessionBackend: touch policy update exceeded 30 seconds");
    std::lock_guard lock(mCancelPublicationMutex);
    if (!isUsable()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    mContext->setIgnoreDisplayTouches(shouldIgnore);
    return ndk::ScopedAStatus::ok();
}

}  // namespace fingerprint
}  // namespace android
