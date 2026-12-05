/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "OplusOpticalEngine.h"

#include "Device.h"
#include "FingerprintCommon.h"
#include "FingerprintConfig.h"
#include "FingerprintNotify.h"
#include "OplusHardwareContext.h"
#include "Utils.h"

#include <android-base/logging.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <utility>
#include <vector>

namespace android {
namespace fingerprint {

namespace {
constexpr int kAuthUireadyTimeoutMs = 1500;
constexpr int kEnrollUireadyTimeoutMs = 500;
// Authentication pipeline attempts; same-index TA capture retries are separate.
constexpr int kMaxAuthAttempts = 3;
// AOSP commonly starts authentication one to two seconds before the finger
// arrives. Keep the pre-armed command for the operation, but send it again from
// the touch path after ten seconds so the TA is not left with stale state.
constexpr uint64_t kAuthPrearmMaxAgeUs = 10'000'000;

class ResetGpioScope {
  public:
    ResetGpioScope(Device& device, const FingerprintConfig* config) : mDevice(device) {
        const auto policy = config != nullptr ? config->resetGpioPolicy()
                                              : FingerprintConfig::ResetGpioPolicy::RaiseOnly;
        if (policy == FingerprintConfig::ResetGpioPolicy::RaiseAndRelease) {
            mRelease = true;
            mStatus = mDevice.retryResetGpioIdle();
        }
        // Stock asserts HIGH on contact. Selector 80 controls the optional LOW.
        if (mStatus == 0) mStatus = mDevice.setGpioResetValue(1);
    }

    ResetGpioScope(const ResetGpioScope&) = delete;
    ResetGpioScope& operator=(const ResetGpioScope&) = delete;
    int status() const { return mStatus; }

    ~ResetGpioScope() {
        if (mRelease && mDevice.setGpioResetValue(0) != 0) {
            LOG(WARNING) << "OplusOpticalEngine: reset idle restoration failed; "
                            "the next owned press must restore it before capture";
        }
    }

  private:
    Device& mDevice;
    bool mRelease = false;
    int mStatus = 0;
};
}  // namespace

OplusOpticalEngine::OplusOpticalEngine(OplusHardwareContext* context)
    : FingerprintEngine(context) {}

void OplusOpticalEngine::refreshTemperature() {
    // The read itself is the shell temperature the driver exposes (thermal
    // zones, not tied to the panel mode); a failed read means the TA gets the
    // driver's "unknown" sentinel, as the vendor sends it.
    if (mContext->device()->lhbmTemperature(&mTemperature) != 0) {
        mTemperature = kUnknownTemperature;
        return;
    }
    if (mTemperature < -29 || mTemperature > 99) {
        mTemperature = kUnknownTemperature;
    }
}

int OplusOpticalEngine::abortEnroll(int ret) {
    // What the vendor's failure path does: tell the framework, end the enroll
    // session in the TA and abort the operation there. The finish is the half
    // that closes the session — without it the aborted enrollment stays open —
    // and the abort has to happen while the transport still works; otherwise
    // every later touch is rejected.
    reportError(isCancelled() ? FingerprintError::CANCELED : FingerprintError::UNABLE_TO_PROCESS);
    enrollFinish();
    cancelChecked("enrollment abort");
    // The framework finishes the client on this error; leave the touch path
    // disarmed so a stray touch cannot capture against the closed session.
    setWorkMode(WorkMode::Idle);
    return ret;
}

int OplusOpticalEngine::abortAuth(int ret) {
    // The vendor ends a failed authenticate with the TA-side finish, which is
    // what releases the operation there. If the TA rejects the finish, cancel
    // as well: an operation left open keeps rejecting every later capture.
    reportError(isCancelled() ? FingerprintError::CANCELED : FingerprintError::UNABLE_TO_PROCESS);
    if (authenticateFinish() != 0) {
        cancelChecked("authentication abort");
    }
    // The framework finishes the client on this error; leave the touch path
    // disarmed so a stray touch cannot capture against the closed session.
    setWorkMode(WorkMode::Idle);
    return ret;
}

// Shared sample guidance only. CaptureReady and accepted/rejected comparisons
// are stage-specific decisions at their callsites, not a universal TA policy.
int OplusOpticalEngine::checkSampleQuality(int32_t result, bool reportAcquired) {
    switch (static_cast<TaResult>(result)) {
        case TaResult::Success:
            return 0;
        case TaResult::EnrollmentGuide:
            if (getWorkMode() == WorkMode::Enroll && mContext->config() != nullptr &&
                !mContext->config()->isLegacyUffTa()) {
                if (reportAcquired && mNotify != nullptr) {
                    mNotify->checkAcquiredInfo(result);
                }
                return 0;
            }
            return kTaNeedRetry;
        case TaResult::CaptureReady:
        case TaResult::CaptureRetry:
        case TaResult::NoMatch:
        case TaResult::NoMatchAlternate:
        case TaResult::Retry:
        case TaResult::RetryAlternate:
            return kTaNeedRetry;
        case TaResult::DuplicateSample:
        case TaResult::AlreadyEnrolled:
        case TaResult::Partial:
        case TaResult::Dirty:
        case TaResult::DirtyAlternate:
        case TaResult::TooFast:
        case TaResult::Private5308:
        case TaResult::TooFastGuide:
        case TaResult::Private5601:
        case TaResult::Private5602:
        case TaResult::DirtyGuide:
        case TaResult::PartialGuide:
        case TaResult::Private5606:
        case TaResult::PartialGuideAlternate:
        case TaResult::TooFastTransport:
            if (reportAcquired && mNotify != nullptr) {
                mNotify->checkAcquiredInfo(result);
            }
            return kTaNeedRetry;
        default:
            // Fatal/unknown results must not reuse unset progress or a stale fid.
            return result;
    }
}

// GOOD allows the framework to withdraw illumination. Enrollment calls this
// after accepted feature extraction; authentication waits for the final compare
// decision because a miss may require another exposure. Stock emits it earlier.
void OplusOpticalEngine::notifyImageAccepted() {
    if (mNotify != nullptr) {
        mNotify->notifyAcquiredGood();
    }
    mContext->perf().mark("acquired");
}

int OplusOpticalEngine::finishEnrollAttempt(bool complete) {
    if (isCancelled() && !complete) {
        if (enrollFinish() != 0) {
            cancelChecked("canceled enrollment Finish");
        }
        setWorkMode(WorkMode::Idle);
        return -ECANCELED;
    }
    const int ret = enrollFinish();
    mContext->perf().mark("finish");
    if (ret != 0) {
        if (!complete) {
            reportError(isCancelled() ? FingerprintError::CANCELED
                                      : FingerprintError::UNABLE_TO_PROCESS);
        } else {
            LOG(WARNING) << "OplusOpticalEngine: enrollment committed, but tail Finish failed: "
                         << ret;
        }
        cancelChecked("enrollment Finish");
        setWorkMode(WorkMode::Idle);
        return ret;
    }
    if (complete) {
        setWorkMode(WorkMode::Idle);
    }
    return 0;
}

int OplusOpticalEngine::finishAuthAttempt(bool authenticated) {
    const int ret = authenticateFinish();
    mContext->perf().mark("finish");
    if (ret != 0) {
        LOG(ERROR) << "OplusOpticalEngine: authenticate finish failed: " << ret;
        const bool cancelled = isCancelled();
        cancelChecked("authentication Finish");
        setWorkMode(WorkMode::Idle);
        // A published match already ended the AIDL client. Preserve the early
        // signed-HAT callback, but do not follow its success with an error.
        if (!authenticated) {
            reportError(cancelled ? FingerprintError::CANCELED
                                  : FingerprintError::UNABLE_TO_PROCESS);
        }
        return ret;
    }
    if (authenticated) {
        setWorkMode(WorkMode::Idle);
    }
    return 0;
}

void OplusOpticalEngine::cancelChecked(const char* operation) {
    const auto result = mContext->cleanupHardware();
    mContext->requireCleanHardware(operation, result);
}

PanelWaitResult OplusOpticalEngine::waitForPanel(int timeoutMs) {
    if (mContext->common() == nullptr) return PanelWaitResult::Withdrawn;
    const auto ready = mContext->common()->waitUiready(timeoutMs, mContext->activeContactToken());
    if (ready.result != PanelWaitResult::Ready) return ready.result;
    mExposureTicket = ready.ticket;
    mContext->panelReadyConsumed(ready.ticket);
    mContext->perf().mark("ui_wait");
    return mContext->common()->waitCaptureSettle(
            mContext->config() != nullptr ? mContext->config()->captureSettleDelayMs() : 0,
            mExposureTicket);
}

int OplusOpticalEngine::retireAuthPress(AuthPressOutcome outcome, int32_t quality) {
    if (!isCancelled() && mNotify != nullptr) {
        switch (outcome) {
            case AuthPressOutcome::NoMatch:
                // A comparison completed. Retire illumination before reporting
                // its one genuine rejection, including the wake-release path.
                notifyImageAccepted();
                mNotify->notifyAuthResult(0, {});
                break;
            case AuthPressOutcome::UnusableImage:
                // This press captured an unusable sample, with no completed
                // rejection. Keep existing quality mappings; do not invent one.
                if (!mNotify->checkAcquiredInfo(quality, false)) mNotify->notifyInsufficient();
                break;
            case AuthPressOutcome::NoImage:
                // No image means no truthful GOOD, quality or match decision.
                break;
        }
    }
    return finishAuthAttempt(false);
}

int OplusOpticalEngine::enrollDown() {
    if (mContext == nullptr || mContext->device() == nullptr) {
        return -1;
    }
    ResetGpioScope resetGpio(*mContext->device(), mContext->config());
    if (resetGpio.status() != 0) return abortEnroll(resetGpio.status());
    mContext->perf().mark("enroll_enter");

    refreshTemperature();
    const int temperatureRet = setEnrollTemperature(mTemperature);
    if (temperatureRet != 0) {
        mContext->perf().mark("abort");
        return abortEnroll(temperatureRet);
    }
    mContext->perf().mark("enroll_down");

    const auto panel = waitForPanel(kEnrollUireadyTimeoutMs);
    if (panel != PanelWaitResult::Ready) {
        if (panel == PanelWaitResult::TimedOut) mContext->perf().mark("ui_timeout");
        return isCancelled() ? abortEnroll(-ECANCELED) : finishEnrollAttempt(false);
    }
    if (isCancelled()) {
        return abortEnroll(-ECANCELED);
    }
    CaptureResult capture = {};
    int ret = captureImg(WorkMode::Enroll, 0, &capture);
    if (ret == -EAGAIN) return finishEnrollAttempt(false);
    if (ret != 0) {
        return abortEnroll(ret);
    }
    if (capture.touchUpTooFast) {
        if (mNotify != nullptr)
            mNotify->checkAcquiredInfo(static_cast<int32_t>(TaResult::TooFastTransport));
        return finishEnrollAttempt(false);
    }
    mContext->perf().mark("capture");
    // CaptureReady is accepted here; it is a retry result at other stages.
    ret = capture.resultType == static_cast<int32_t>(TaResult::CaptureReady)
                  ? 0
                  : checkSampleQuality(capture.resultType);
    if (ret == kTaNeedRetry) {
        return finishEnrollAttempt(false);
    }
    if (ret != 0) {
        return abortEnroll(ret);
    }

    int32_t feature = 0;
    if (isCancelled()) {
        return abortEnroll(-ECANCELED);
    }
    const int featureRet = getFeature(WorkMode::Enroll, 0, &feature);
    if (featureRet != 0) {
        return abortEnroll(featureRet);
    }
    mContext->perf().mark("feature");
    ret = checkSampleQuality(feature);
    if (ret == kTaNeedRetry) {
        return finishEnrollAttempt(false);
    }
    if (ret != 0) {
        return abortEnroll(ret);
    }

    int32_t acquired = 0;
    uint32_t fid = 0;
    int32_t remaining = 0;
    if (isCancelled()) {
        return abortEnroll(-ECANCELED);
    }
    notifyImageAccepted();
    ret = enrollImage(&acquired, &fid, &remaining);
    if (ret != 0) {
        return abortEnroll(ret);
    }
    mContext->perf().mark("enroll_image");
    ret = checkSampleQuality(acquired);
    if (ret == kTaNeedRetry) {
        return finishEnrollAttempt(false);
    }
    if (ret != 0 || remaining < 0 || fid > static_cast<uint32_t>(INT32_MAX) ||
        (remaining == 0 && fid == 0)) {
        return abortEnroll(ret != 0 ? ret : -1);
    }

    const bool complete = remaining == 0;
    if (isCancelled()) {
        return abortEnroll(-ECANCELED);
    }
    if (complete) {
        if (mNotify == nullptr || !mNotify->tryBeginEnrollmentCommit()) {
            return abortEnroll(-ECANCELED);
        }
        const int saveRet = enrollSaveTemplate();
        if (saveRet != 0) {
            // An uncertain reply cannot prove that trusted storage was unchanged.
            LOG(ERROR) << "OplusOpticalEngine: cannot save the enroll template: " << saveRet;
            return abortEnroll(saveRet);
        }
        mContext->perf().mark("save");
        // Save writes the matched JV secure template/global DB. V1/V2 and V3
        // normally notify this success before common Finish; do not turn a
        // later cleanup error into an unreported committed enrollment.
        // A conforming STRONG HAL also updates its authenticator ID before
        // remaining=0. The selected stock TA owns that update internally, but
        // this host has no independent trusted rotation primitive to verify it;
        // preserve the stock commit ordering rather than inventing an ID.
        setWorkMode(WorkMode::Idle);
        mNotify->notifyEnrollResult(fid, 0);
        mContext->perf().mark("notify");
    }
    // The vendor finishes each enroll press, including recoverable frames;
    // only the final stored template terminates the Binder operation.
    const int finishRet = finishEnrollAttempt(complete);
    if (finishRet != 0) {
        return finishRet;
    }
    if (!complete && mNotify != nullptr) {
        mNotify->notifyEnrollResult(fid, remaining);
        mContext->perf().mark("notify");
    }

    if (complete) {
        std::vector<uint32_t> fingerIds;
        const int enumerateRet = enumerate(&fingerIds);
        if (enumerateRet != 0) {
            LOG(ERROR) << "OplusOpticalEngine: enumeration after enroll failed: " << enumerateRet;
        } else {
            LOG(VERBOSE) << "OplusOpticalEngine: enrollments after save: " << fingerIds.size();
        }
    }
    mContext->perf().mark("enumerate");
    return 0;
}

int OplusOpticalEngine::prepareAuthenticate() {
    if (mContext == nullptr || mContext->device() == nullptr) {
        return -1;
    }
    // AOSP starts the authentication operation before the finger arrives. The
    // TA start command only carries the temperature and panel brightness, so
    // send it here and keep it off the touch path. A failure is retried by
    // authenticateDown() when the touch actually arrives.
    mAuthPrepared.reset();
    if (mContext->config() != nullptr &&
        mContext->config()->resetGpioPolicy() ==
                FingerprintConfig::ResetGpioPolicy::RaiseAndRelease) {
        // Stock starts2013 after the owned HIGH. Do not cache a start issued
        // against idle LOW or invalidate it with the later reset transition.
        return 0;
    }
    const auto prearmStart = std::chrono::steady_clock::now();
    refreshTemperature();
    const int ret = FingerprintEngine::authenticateStart();
    if (ret == 0) {
        mAuthPrepared = PreparedAuthentication{Utils::getBootTimeUs(), mAuthStartBrightness};
    }
    mContext->perf().recordSetup("prearm", PerfTrace::elapsedUs(prearmStart));
    return ret;
}

int OplusOpticalEngine::authenticateStart() {
    refreshTemperature();
    return FingerprintEngine::authenticateStart();
}

int OplusOpticalEngine::authenticateDown() {
    if (mContext == nullptr || mContext->device() == nullptr) {
        return -1;
    }
    ResetGpioScope resetGpio(*mContext->device(), mContext->config());
    if (resetGpio.status() != 0) return abortAuth(resetGpio.status());
    mContext->perf().mark("auth_enter");
    const ContactToken contact = mContext->activeContactToken();

    const auto cached = std::exchange(mAuthPrepared, std::nullopt);
    bool prepared = false;
    if (cached) {
        const uint64_t now = Utils::getBootTimeUs();
        prepared = now - cached->atUs <= kAuthPrearmMaxAgeUs &&
                   readCurrentBrightness() == cached->brightness;
    }
    const int startRet = prepared ? 0 : authenticateStart();
    if (startRet != 0) {
        return abortAuth(startRet);
    }
    mContext->perf().mark("auth_start");

    const auto panel = waitForPanel(kAuthUireadyTimeoutMs);
    if (panel != PanelWaitResult::Ready) {
        if (isCancelled()) return abortAuth(-ECANCELED);
        if (panel == PanelWaitResult::TimedOut) {
            mContext->retireWakeContact(contact);
            mContext->perf().mark("ui_timeout");
        }
        return retireAuthPress(AuthPressOutcome::NoImage);
    }
    const bool releasedDuringWake = mContext->wakeContactReleased(contact);
    AuthPressOutcome outcome = AuthPressOutcome::NoImage;
    int32_t lastAcquired = 0;
    const auto retire = [&] { return retireAuthPress(outcome, lastAcquired); };
    for (int attempt = 0; attempt < kMaxAuthAttempts; ++attempt) {
        if (isCancelled()) {
            return abortAuth(-ECANCELED);
        }
        if (releasedDuringWake && attempt > 0) {
            return retire();
        }
        CaptureResult capture = {};
        int ret = captureImg(WorkMode::Authenticate, static_cast<uint32_t>(attempt), &capture,
                             !releasedDuringWake);
        if (ret == -EAGAIN) return retire();
        if (ret != 0) {
            return abortAuth(ret);
        }
        if (capture.touchUpTooFast) {
            if (outcome != AuthPressOutcome::NoMatch) outcome = AuthPressOutcome::UnusableImage;
            lastAcquired = static_cast<int32_t>(TaResult::TooFastTransport);
            return retire();
        }
        if (outcome != AuthPressOutcome::NoMatch) outcome = AuthPressOutcome::UnusableImage;
        lastAcquired = capture.resultType;
        if (capture.resultType == static_cast<int32_t>(TaResult::NoMatchAlternate)) {
            // Capture preprocessing is not a completed comparison rejection.
            return retire();
        }
        mContext->perf().mark("capture");
        ret = capture.resultType == static_cast<int32_t>(TaResult::CaptureReady)
                      ? 0
                      : checkSampleQuality(capture.resultType, false);
        if (ret == kTaNeedRetry) {
            if (releasedDuringWake) return retire();
            continue;
        }
        if (ret != 0) {
            return abortAuth(ret);
        }
        int32_t feature = 0;
        if (isCancelled()) {
            return abortAuth(-ECANCELED);
        }
        ret = getFeature(WorkMode::Authenticate, static_cast<uint32_t>(attempt), &feature);
        if (ret != 0) {
            return abortAuth(ret);
        }
        mContext->perf().mark("feature");
        lastAcquired = feature;
        ret = checkSampleQuality(feature, false);
        if (ret == kTaNeedRetry) {
            if (releasedDuringWake) return retire();
            continue;
        }
        if (ret != 0) {
            return abortAuth(ret);
        }
        int32_t fingerId = 0;
        int32_t result = 0;
        bool studyRequested = false;
        std::array<uint8_t, kHwAuthTokenSize> token = {};
        ret = authenticateCompare(static_cast<uint32_t>(attempt), &fingerId, &result, &token,
                                  &studyRequested);
        if (ret != 0) return abortAuth(ret);
        if (fingerId < 0) {
            LOG(ERROR) << "OplusOpticalEngine: enrollment ID does not fit AIDL int32";
            return abortAuth(-ERANGE);
        }
        mContext->perf().mark("compare");
        const bool noMatch = result == static_cast<int32_t>(TaResult::NoMatch) ||
                             result == static_cast<int32_t>(TaResult::NoMatchAlternate) ||
                             (result == 0 && fingerId == 0);
        if (noMatch) outcome = AuthPressOutcome::NoMatch;
        const bool canRetry =
                !releasedDuringWake && attempt + 1 < kMaxAuthAttempts && !isTouchReleased();
        if (noMatch) {
            if (canRetry && result != static_cast<int32_t>(TaResult::NoMatchAlternate)) continue;
            return retireAuthPress(AuthPressOutcome::NoMatch);
        }
        const int compareRet = checkSampleQuality(result, false);
        if (compareRet == kTaNeedRetry) {
            if (canRetry) continue;
            if (isCancelled()) return abortAuth(-ECANCELED);
            if (outcome == AuthPressOutcome::NoMatch) return retire();
            // No terminal comparison decision was recovered at this stage.
            return abortAuth(kTaNeedRetry);
        }
        if (compareRet != 0) {
            return abortAuth(compareRet);
        }
        if (isCancelled()) return abortAuth(-ECANCELED);
        // A terminal accepted comparison carries the original trusted HAT.
        notifyImageAccepted();
        if (mNotify != nullptr) mNotify->notifyAuthResult(static_cast<uint32_t>(fingerId), token);
        mContext->perf().mark("result_queued");
        if (studyRequested && !isCancelled()) {
            const bool split =
                    mContext->config() != nullptr && mContext->config()->studySplitEnabled();
            const int studyRet = split ? authenticateStudySplit(static_cast<uint32_t>(fingerId))
                                       : authenticateStudy(static_cast<uint32_t>(fingerId));
            if (studyRet != 0) {
                LOG(WARNING) << "OplusOpticalEngine: template study failed: " << studyRet;
            }
            mContext->perf().mark("study");
        }
        return finishAuthAttempt(true);
    }
    return retire();
}

}  // namespace fingerprint
}  // namespace android
