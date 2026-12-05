/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "FingerprintEngine.h"

#include "ByteBuffer.h"
#include "Device.h"
#include "FingerprintCommon.h"
#include "FingerprintConfig.h"
#include "FingerprintNotify.h"
#include "FpCa.h"
#include "OplusHardwareContext.h"
#include "Utils.h"

#include <android-base/logging.h>
#include <android-base/unique_fd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <ctime>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <limits>
#include <span>

namespace android {
namespace fingerprint {

namespace {
constexpr char kCaliPath[] = "/mnt/vendor/persist/fingerprint/fingerprint_cali.bin";
// The captured factory blob for the initial qualified profile is 51,416 bytes. Keep a small
// explicit ceiling for this qualified profile so corrupt sparse files cannot trigger an unbounded
// sequence of secure calls during initialization.
constexpr uint64_t kMaxCalibrationFileSize = 64 * 1024;
constexpr const char* kBrightnessPaths[] = {
        "/sys/class/leds/lcd-backlight/brightness",
        "/sys/class/backlight/panel0-backlight/brightness",
};
}  // namespace

FingerprintEngine::FingerprintEngine(OplusHardwareContext* context) : mContext(context) {}

FingerprintEngine::~FingerprintEngine() = default;

uint32_t FingerprintEngine::readCurrentBrightness() {
    for (const char* path : kBrightnessPaths) {
        std::ifstream in(path);
        int64_t value = -1;
        if (in >> value && value >= 0 &&
            static_cast<uint64_t>(value) <= std::numeric_limits<uint32_t>::max()) {
            return static_cast<uint32_t>(value);
        }
    }
    // Stock leaves this input zero if neither current-brightness path is usable.
    return 0;
}

int FingerprintEngine::sendTa(std::span<uint8_t> buffer) {
    std::lock_guard lock(mCommandMutex);
    return sendTaLocked(buffer);
}

int FingerprintEngine::sendTaLocked(std::span<uint8_t> buffer) {
    if (mContext == nullptr || mContext->ca() == nullptr) {
        return -1;
    }
    // A successful Cancel covers only the commands preceding it. Any later
    // trusted call, including one with an uncertain reply, needs fresh cleanup.
    if (readU32(buffer, offsetof(ta::Header, command)) != static_cast<uint32_t>(TaCmd::Cancel)) {
        mCancelSent.store(false);
    }
    if (!mContext->perf().active()) return mContext->ca()->sendCommand(buffer);
    const auto start = std::chrono::steady_clock::now();
    const int ret = mContext->ca()->sendCommand(buffer);
    mContext->perf().recordTa(readU32(buffer, offsetof(ta::Header, command)),
                              PerfTrace::elapsedUs(start));
    return ret;
}

int FingerprintEngine::sendPressCommand(std::span<uint8_t> buffer) {
    std::lock_guard lock(mCommandMutex);
    if (isCancelled()) return -ECANCELED;
    return sendTaLocked(buffer);
}

int FingerprintEngine::sendCaptureCommand(std::span<uint8_t> buffer) {
    std::lock_guard lock(mCommandMutex);
    if (isCancelled()) return -ECANCELED;
    if (isTouchReleased() || (mContext != nullptr && mContext->common() != nullptr &&
                              !mContext->common()->isExposureReady(mExposureTicket)))
        return -EAGAIN;
    return sendTaLocked(buffer);
}

int FingerprintEngine::writeCalibrationData(int fd, uint32_t total, bool& transferAttempted) {
    for (uint64_t offset = 0; offset < total; offset += ta::kCalibrationChunkSize) {
        const uint32_t chunk = static_cast<uint32_t>(
                std::min<uint64_t>(ta::kCalibrationChunkSize, total - offset));
        auto prefix = ta::command<ta::CalibrationPrefix>(kModuleCalibrate);
        prefix.totalSize = total;
        prefix.offset = static_cast<uint32_t>(offset);
        prefix.chunkSize = chunk;
        // One bounded packet, including zeroed reserved/trailer bytes. Opening
        // once and streaming avoids a file-sized allocation or path reopens.
        std::vector<uint8_t> request(sizeof(prefix) + chunk + ta::kCalibrationTrailerSize, 0);
        memcpy(request.data(), &prefix, sizeof(prefix));
        size_t received = 0;
        while (received < chunk) {
            const ssize_t count =
                    ::read(fd, request.data() + sizeof(prefix) + received, chunk - received);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) return -EIO;
            received += static_cast<size_t>(count);
        }
        transferAttempted = true;
        const int ret = sendTa(request);
        if (ret != 0) {
            LOG(ERROR) << "FingerprintEngine: calibration transfer failed: " << ret;
            return ret;
        }
    }
    return 0;
}

int FingerprintEngine::init() {
    mHmacKeyReady = false;
    mCalibrationReady = false;
    auto request = ta::command<ta::InitCommand>();
    const int ret = sendTa(request);
    if (ret != 0) {
        LOG(ERROR) << "FingerprintEngine: init command failed: " << ret;
        return ret;
    }

    const uint32_t caliState = request.calibrationState;
    mCalibrationReady = caliState == 1;
    LOG(INFO) << "FingerprintEngine: calibration state " << caliState;
    if (caliState == 0) {
        ::android::base::unique_fd file(::open(kCaliPath, O_RDONLY | O_CLOEXEC | O_NONBLOCK));
        struct stat before = {};
        if (file.get() < 0 || fstat(file.get(), &before) != 0 || !S_ISREG(before.st_mode) ||
            before.st_size <= 0 ||
            static_cast<uint64_t>(before.st_size) > kMaxCalibrationFileSize) {
            // Stock keeps metadata available while uncalibrated. Never create
            // or repair factory data just to make operation admission succeed.
            LOG(WARNING) << "FingerprintEngine: calibration file unavailable or invalid; "
                            "biometric operations remain disabled";
        } else {
            bool transferAttempted = false;
            int calibrationRet = writeCalibrationData(
                    file.get(), static_cast<uint32_t>(before.st_size), transferAttempted);
            struct stat after = {};
            if (calibrationRet == 0 &&
                (fstat(file.get(), &after) != 0 || before.st_size != after.st_size ||
                 before.st_mtim.tv_sec != after.st_mtim.tv_sec ||
                 before.st_mtim.tv_nsec != after.st_mtim.tv_nsec)) {
                calibrationRet = -EIO;
            }
            if (calibrationRet == 0) {
                mCalibrationReady = true;
            } else if (transferAttempted) {
                // A partly applied/uncertain trusted transfer is not rolled
                // back by host bookkeeping. Unwind and retry from a new TA.
                return calibrationRet;
            } else {
                LOG(WARNING) << "FingerprintEngine: incomplete calibration input; "
                                "biometric operations remain disabled";
            }
        }
    }

    FingerprintConfig* config = mContext->config();
    if (config == nullptr) {
        return -1;
    }
    // Delay 1 defers retrieval. All other values fetch now, as the vendor does.
    return config->hmacKeyDelay() == 1 ? 0 : ensureHmacKey();
}

int FingerprintEngine::ensureHmacKey() {
    // Deferred provisioning forwards command 2020 to the fingerprint TA too.
    // Keep that call and its cleanup acknowledgement under the command owner.
    std::lock_guard commandLock(mCommandMutex);
    if (mHmacKeyReady) {
        return 0;
    }
    if (mContext == nullptr || mContext->ca() == nullptr) {
        return -1;
    }
    int ret = -1;
    for (int attempt = 0; attempt < 2; ++attempt) {
        mCancelSent.store(false);
        ret = mContext->ca()->sendHmacKeyToFpta();
        if (ret == 0) {
            mHmacKeyReady = true;
            return 0;
        }
        LOG(WARNING) << "FingerprintEngine: HMAC transfer attempt " << attempt + 1
                     << " failed: " << ret;
    }
    return ret;
}

int FingerprintEngine::setActiveGroup(uint32_t groupId, const char* path) {
    if (path == nullptr || path[0] == '\0') return -EINVAL;
    auto request = ta::command<ta::ActiveGroupCommand>();
    const size_t length = strnlen(path, request.path.size());
    if (length == request.path.size()) return -ENAMETOOLONG;
    request.groupId = groupId;
    memcpy(request.path.data(), path, length);
    return sendTa(request);
}

int FingerprintEngine::preEnroll(uint64_t* challenge) {
    if (challenge == nullptr) {
        return -1;
    }
    auto request = ta::command<ta::PreEnrollCommand>();
    const int ret = sendTa(request);
    if (ret == 0) {
        *challenge = request.challenge;
    }
    return ret;
}

int FingerprintEngine::postEnroll() {
    auto request = ta::command<ta::PostEnrollCommand>();
    return sendTa(request);
}

int FingerprintEngine::enroll(const std::array<uint8_t, kHwAuthTokenSize>& token,
                              uint32_t groupId) {
    if (!mCalibrationReady) return -ENODATA;
    const int hmacRet = ensureHmacKey();
    if (hmacRet != 0) {
        return hmacRet;
    }
    auto request = ta::command<ta::EnrollCommand>();
    request.groupId = groupId;
    memcpy(&request.authToken, token.data(), sizeof(request.authToken));
    const int ret = sendTa(request);
    if (ret == 0 && request.result == kTaEnrollTimeout) {
        LOG(ERROR) << "FingerprintEngine: enrollment token expired";
        return kTaEnrollTimeout;
    }
    return ret;
}

int FingerprintEngine::setEnrollTemperature(int32_t temperature) {
    auto request = ta::command<ta::EnrollTemperatureCommand>();
    request.temperature = temperature;
    return sendPressCommand(ta::bytes(request));
}

int FingerprintEngine::enrollImage(int32_t* acquiredInfo, uint32_t* fid, int32_t* remaining) {
    auto request = ta::command<ta::EnrollImageCommand>();
    const int ret = sendPressCommand(ta::bytes(request));
    if (acquiredInfo != nullptr) {
        *acquiredInfo = request.result;
    }
    if (fid != nullptr) {
        *fid = request.fingerId;
    }
    if (remaining != nullptr) {
        *remaining = request.remaining;
    }
    return ret;
}

int FingerprintEngine::enrollSaveTemplate() {
    auto request = ta::command<ta::SaveTemplateCommand>();
    return sendPressCommand(ta::bytes(request));
}

int FingerprintEngine::enrollFinish() {
    auto request = ta::command<ta::EnrollFinishCommand>();
    return sendTa(request);
}

int FingerprintEngine::getAuthenticatorId(uint64_t* authenticatorId) {
    auto request = ta::command<ta::AuthenticatorIdCommand>();
    const int ret = sendTa(request);
    if (ret == 0 && authenticatorId != nullptr) {
        *authenticatorId = request.authenticatorId;
    }
    return ret;
}

int FingerprintEngine::getFeature(WorkMode mode, uint32_t retryIndex, int32_t* result) {
    auto request = ta::command<ta::FeatureCommand>();
    request.retryIndex = retryIndex;
    request.mode = mode;
    const int ret = sendPressCommand(ta::bytes(request));
    if (result != nullptr) {
        *result = request.result;
    }
    return ret;
}

int FingerprintEngine::captureImg(WorkMode mode, uint32_t retryIndex, CaptureResult* result,
                                  bool allowRetry) {
    auto request = ta::command<ta::CaptureCommand>();
    request.retryIndex = retryIndex;
    request.mode = mode;

    time_t now = time(nullptr);
    struct tm tm = {};
    localtime_r(&now, &tm);
    request.date = ta::packCaptureDate(tm);

    int ret = sendCaptureCommand(ta::bytes(request));
    if (ret != 0) {
        return ret;
    }

    // A tap that ends while the TA is capturing makes it ask for the finger-lift
    // status; it then has to see the capture again before it settles on a
    // result. Run the exchange the way the vendor does: transmit, and only run
    // the capture once more if the TA asked for it.
    const bool touchUpSupported =
            mContext->config() != nullptr && mContext->config()->supportsTouchUpStatus();
    if (touchUpSupported && request.response.needTouchUp != 0) {
        int32_t askedToRetry = 0;
        const int touchUpRet = transTouchUpStatusAndFinish(&askedToRetry);
        if (touchUpRet != 0) {
            return touchUpRet;
        }
        if (askedToRetry != 0) {
            if (!allowRetry) return -EAGAIN;
            request.response = {};
            ret = sendCaptureCommand(ta::bytes(request));
            if (ret != 0) {
                return ret;
            }
            if (request.response.needTouchUp != 0) {
                const int finishRet = transTouchUpStatusAndFinish(nullptr);
                if (finishRet != 0) {
                    return finishRet;
                }
            }
        }
    }

    // This shortcut is established for the legacy profile. Modern profiles
    // use the requested touch-up exchange above, whose first reply must not be
    // discarded by an unconditional retry. Both sends retain index and date.
    if (allowRetry && !touchUpSupported && !isTouchReleased() &&
        request.response.result == static_cast<int32_t>(TaResult::CaptureRetry)) {
        request.response = {};
        ret = sendCaptureCommand(ta::bytes(request));
        if (ret != 0) return ret;
    }

    if (result != nullptr) {
        result->resultType = request.response.result;
        result->touchUpTooFast =
                isTouchReleased() && (!touchUpSupported || (request.response.result == 0 &&
                                                            request.response.ignoreTooFast == 0));
    }
    return 0;
}

int FingerprintEngine::transTouchUpStatusAndFinish(int32_t* retry) {
    if (retry != nullptr) {
        *retry = 0;
    }
    if (mContext->config() != nullptr && !mContext->config()->supportsTouchUpStatus()) {
        return 0;
    }
    auto request = ta::command<ta::TouchUpCommand>();
    request.fingerUpPending = isTouchReleased() ? 1 : 0;
    const int ret = sendPressCommand(ta::bytes(request));
    if (retry != nullptr) {
        *retry = request.retry;
    }
    return ret;
}

int FingerprintEngine::authenticate(uint64_t operationId, uint32_t groupId) {
    if (!mCalibrationReady) return -ENODATA;
    const int hmacRet = ensureHmacKey();
    if (hmacRet != 0) {
        return hmacRet;
    }
    auto request = ta::command<ta::AuthenticateCommand>();
    request.groupId = groupId;
    request.operationId = operationId;
    return sendTa(request);
}

int FingerprintEngine::prepareAuthenticate() {
    return 0;
}

int FingerprintEngine::authenticateStart() {
    auto request = ta::command<ta::AuthStartCommand>();
    request.startFlag = 1;
    request.temperature = mTemperature;
    mAuthStartBrightness = readCurrentBrightness();
    request.brightness = mAuthStartBrightness;
    return sendPressCommand(ta::bytes(request));
}

int FingerprintEngine::authenticateCompare(uint32_t retryIndex, int32_t* fingerId, int32_t* result,
                                           std::array<uint8_t, kHwAuthTokenSize>* token,
                                           bool* studyRequested) {
    auto request = ta::command<ta::AuthCompareCommand>();
    request.retryIndex = retryIndex;
    const int ret = sendPressCommand(ta::bytes(request));
    if (fingerId != nullptr) {
        *fingerId = request.fingerId;
    }
    if (result != nullptr) {
        *result = request.result;
    }
    if (studyRequested != nullptr) {
        *studyRequested = ret == 0 && request.studyRequested == 1;
    }
    if (ret == 0 && token != nullptr) {
        memcpy(token->data(), &request.authToken, sizeof(request.authToken));
    }
    return ret;
}

int FingerprintEngine::authenticateStudy(uint32_t fingerId) {
    auto request = ta::command<ta::AuthStudyCommand>();
    request.fingerId = fingerId;
    return sendPressCommand(ta::bytes(request));
}

int FingerprintEngine::authenticateStudySplit(uint32_t fingerId) {
    constexpr int kMaxSteps = 64;
    ta::StudyState state = {};
    state.action = ta::StudyAction::Complete;
    for (int step = 0; step < kMaxSteps; ++step) {
        if (isCancelled()) {
            return -ECANCELED;
        }
        auto request = ta::command<ta::AuthStudyStepCommand>();
        request.fingerId = fingerId;
        request.state = state;
        const int ret = sendPressCommand(ta::bytes(request));
        if (ret != 0) {
            return ret;
        }
        state = request.state;
        if (state.action == ta::StudyAction::Complete) {
            return 0;
        }
        // The inspected UFF study state machine yields through code 13,
        // stock's do_nothing callback. Preserve all opaque state between calls.
        // Other entries in that shared table are factory/calibration actions;
        // do not silently acknowledge an unsupported hardware action as done.
        if (state.action != ta::StudyAction::Yield) {
            LOG(WARNING) << "FingerprintEngine: unsupported split-study action "
                         << static_cast<int32_t>(state.action);
            return -EOPNOTSUPP;
        }
        state.callbackResult = 0;
    }
    LOG(WARNING) << "FingerprintEngine: split study exceeded the stage limit";
    return -ETIMEDOUT;
}

int FingerprintEngine::authenticateFinish() {
    auto request = ta::command<ta::AuthFinishCommand>();
    return sendTa(request);
}

int FingerprintEngine::enumerate(std::vector<uint32_t>* fingerIds) {
    if (fingerIds != nullptr) fingerIds->clear();
    auto request = ta::command<ta::EnumerateCommand>();
    const int ret = sendTa(request);
    if (ret != 0) return ret;

    const uint32_t count = request.count;
    if (count > request.fingerIds.size()) {
        LOG(ERROR) << "FingerprintEngine: invalid enrollment count: " << count;
        return -1;
    }
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t id = request.fingerIds[i];
        if (id == 0 || id > static_cast<uint32_t>(INT32_MAX)) {
            LOG(ERROR) << "FingerprintEngine: enrollment ID does not fit AIDL int32";
            return -ERANGE;
        }
        for (uint32_t previous = 0; previous < i; ++previous) {
            if (request.fingerIds[previous] == id) {
                LOG(ERROR) << "FingerprintEngine: duplicate enrollment ID in TA metadata";
                return -EPROTO;
            }
        }
    }
    if (fingerIds != nullptr) {
        fingerIds->assign(request.fingerIds.begin(), request.fingerIds.begin() + count);
    }
    return 0;
}

int FingerprintEngine::remove(uint32_t groupId, uint32_t fingerId) {
    if (fingerId == 0) return -EINVAL;
    auto request = ta::command<ta::RemoveFingerCommand>();
    request.groupId = groupId;
    request.fingerId = fingerId;
    const int ret = sendTa(request);
    if (ret != 0) {
        LOG(ERROR) << "FingerprintEngine: remove failed: " << ret;
        return ret;
    }
    return ret;
}

void FingerprintEngine::setWorkMode(WorkMode mode) {
    // Arming an operation clears the previous cancellation; leaving the mode
    // keeps it, so a cancel that lands before the touch still stops the worker.
    if (mode != WorkMode::Idle) {
        std::lock_guard lock(mCommandMutex);
        mCancelled = false;
        mCancelSent = false;
    }
    mWorkMode = mode;
}

int FingerprintEngine::doTouchDownEvent() {
    if (mWorkMode == WorkMode::Detect) {
        setWorkMode(WorkMode::Idle);
        // The keyguard only wants to know that a finger is there; the real
        // authentication is started by the framework after this callback.
        if (mNotify != nullptr) {
            mNotify->notifyInteractionDetected();
        }
        if (mContext != nullptr) {
            mContext->perf().mark("detect_notify");
        }
        return 0;
    }
    if (mWorkMode == WorkMode::Enroll) {
        return enrollDown();
    }
    if (mWorkMode == WorkMode::Authenticate) {
        return authenticateDown();
    }
    return 0;
}

int FingerprintEngine::doTouchUpEvent(bool invalidateReadiness) {
    mTouchReleased = true;
    if (invalidateReadiness && mContext != nullptr && mContext->common() != nullptr) {
        mContext->common()->cancelUiready();
    }
    return 0;
}

void FingerprintEngine::onInputEventsLost() {
    // The backend decides commit/setup ownership before applying cancellation.
    // Never write core state after publishing an operation-ending notification.
    if (mNotify != nullptr) (void)mNotify->notifyInputLost();
}

void FingerprintEngine::reportError(FingerprintError error) {
    if (mNotify != nullptr) {
        mNotify->notifyError(error);
    }
}

int FingerprintEngine::cancel() {
    return cancelAndRestore().status();
}

CleanupResult FingerprintEngine::cancelAndRestore() {
    mCancelled = true;
    // The TA has to be told as well: an abort that only stops the HAL locally
    // leaves the algorithm in the aborted operation's state, and every later
    // enroll or authenticate touch is rejected.
    auto request = ta::command<ta::CancelCommand>();
    std::lock_guard lock(mCommandMutex);
    CleanupResult result;
    if (!mCancelSent.load()) {
        result.taStatus = sendTaLocked(ta::bytes(request));
        if (result.taStatus == 0) mCancelSent.store(true);
    }
    // An active worker owns its per-press release, including error exits.
    // With no press in flight, cancellation can restore the configured idle
    // level directly after the TA has seen Cancel.
    if (!mTouchActive && mContext != nullptr && mContext->config() != nullptr &&
        mContext->config()->resetGpioPolicy() ==
                FingerprintConfig::ResetGpioPolicy::RaiseAndRelease &&
        mContext->device() != nullptr) {
        result.resetStatus = mContext->device()->setGpioResetValue(0);
    }
    return result;
}

void FingerprintEngine::requestCancel() {
    mCancelled = true;
    mWorkMode = WorkMode::Idle;
    if (mContext != nullptr && mContext->common() != nullptr) {
        mContext->common()->cancelUiready();
    }
}

}  // namespace fingerprint
}  // namespace android
