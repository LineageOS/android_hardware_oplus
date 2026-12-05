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
#include "PerfTrace.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/scopeguard.h>
#include <android-base/unique_fd.h>
#include <fcntl.h>
#include <sys/stat.h>

#include <chrono>
#include <ctime>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <limits>
#include <span>

namespace android {
namespace fingerprint {

namespace {
constexpr char kCaliPath[] = "/mnt/vendor/persist/fingerprint/fingerprint_cali.bin";
// One bounded calibration transfer, using the same 1 MiB chunk budget as the
// stock loader. Do not derive a cross-sensor limit from one factory blob's size.
// The file is checked for concurrent changes and never modified here.
constexpr uint64_t kMaxCalibrationFileSize = ta::kCalibrationChunkSize;
constexpr uint64_t kLegacyCalibrationFileSize = 64 * 1024;
constexpr const char* kBrightnessPaths[] = {
        "/sys/class/leds/lcd-backlight/brightness",
        "/sys/class/backlight/panel0-backlight/brightness",
};
}  // namespace

FingerprintEngine::FingerprintEngine(OplusHardwareContext* context, FingerprintNotify& notify)
    : mContext(context), mNotify(notify) {}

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
    mCancelSent = false;
    if (!mContext->perf().active()) return mContext->ca()->sendCommand(buffer);
    const uint32_t command = readU32(buffer, offsetof(ta::Header, command));
    const auto start = std::chrono::steady_clock::now();
    const int ret = mContext->ca()->sendCommand(buffer);
    mContext->perf().recordTa(command, PerfTrace::elapsedUs(start));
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
    static_assert(kLegacyCalibrationFileSize <= ta::kCalibrationChunkSize);
    auto prefix = ta::command<ta::CalibrationPrefix>(kModuleCalibrate);
    prefix.totalSize = total;
    prefix.chunkSize = total;
    std::vector<uint8_t> request(sizeof(prefix) + total + ta::kCalibrationTrailerSize, 0);
    memcpy(request.data(), &prefix, sizeof(prefix));
    if (!android::base::ReadFully(fd, request.data() + sizeof(prefix), total)) return -EIO;
    transferAttempted = true;
    const int ret = sendTa(request);
    if (ret != 0) LOG(ERROR) << "FingerprintEngine: calibration transfer failed: " << ret;
    return ret;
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
    LOG(DEBUG) << "FingerprintEngine: calibration state " << caliState;
    if (caliState == 0) {
        ::android::base::unique_fd file(::open(kCaliPath, O_RDONLY | O_CLOEXEC | O_NONBLOCK));
        struct stat before = {};
        const uint64_t calibrationLimit = mContext->selectedTa() == TaName::UffJv
                                                  ? kLegacyCalibrationFileSize
                                                  : kMaxCalibrationFileSize;
        if (file.get() < 0 || fstat(file.get(), &before) != 0 || !S_ISREG(before.st_mode) ||
            before.st_size <= 0 || static_cast<uint64_t>(before.st_size) > calibrationLimit) {
            // Stock keeps metadata available while uncalibrated. Never create
            // or repair factory data just to make operation admission succeed.
            LOG(WARNING) << "FingerprintEngine: calibration file unavailable or invalid; "
                            "enrollment and authentication remain disabled";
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
                                "enrollment and authentication remain disabled";
            }
        }
    } else if (!mCalibrationReady) {
        LOG(WARNING) << "FingerprintEngine: unsupported calibration state " << caliState
                     << "; enrollment and authentication remain disabled";
    }

    const auto* config = mContext->config();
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
        mCancelSent = false;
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

int FingerprintEngine::ensureSessionReady() {
    if (!mCalibrationReady) return -ENODATA;
    return ensureHmacKey();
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

int FingerprintEngine::preEnroll(uint64_t& challenge) {
    auto request = ta::command<ta::PreEnrollCommand>();
    const int ret = sendTa(request);
    if (ret == 0) challenge = request.challenge;
    return ret;
}

int FingerprintEngine::postEnroll() {
    auto request = ta::command<ta::PostEnrollCommand>();
    return sendTa(request);
}

int FingerprintEngine::enroll(const hw_auth_token_t& token, uint32_t groupId) {
    const int readyRet = ensureSessionReady();
    if (readyRet != 0) return readyRet;
    auto request = ta::command<ta::EnrollCommand>();
    request.groupId = groupId;
    request.authToken = token;
    const int ret = sendTa(request);
    if (ret == 0 && request.result == kTaEnrollTimeout) {
        LOG(ERROR) << "FingerprintEngine: enrollment token expired";
        return kTaEnrollTimeout;
    }
    return ret;
}

int FingerprintEngine::enrollFinish() {
    auto request = ta::command<ta::EnrollFinishCommand>();
    return sendTa(request);
}

int FingerprintEngine::getAuthenticatorId(uint64_t& authenticatorId) {
    auto request = ta::command<ta::AuthenticatorIdCommand>();
    const int ret = sendTa(request);
    if (ret == 0) authenticatorId = request.authenticatorId;
    return ret;
}

int FingerprintEngine::getFeature(WorkMode mode, uint32_t retryIndex, int32_t& result) {
    auto request = ta::command<ta::FeatureCommand>();
    request.retryIndex = retryIndex;
    request.mode = mode;
    const int ret = sendPressCommand(ta::bytes(request));
    if (ret == 0) result = request.result;
    return ret;
}

int FingerprintEngine::captureImg(WorkMode mode, uint32_t retryIndex, CaptureResult& result,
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

    // The TA can request the current lift status even while the finger is down.
    // Firmware that leaves the zeroed response field untouched skips this step.
    if (request.response.needTouchUp == 1) {
        ta::TouchUpCommand status;
        const auto sendTouchUpStatus = [this, &status] {
            status = ta::command<ta::TouchUpCommand>();
            status.fingerUpPending = isTouchReleased();
            return sendPressCommand(ta::bytes(status));
        };
        ret = sendTouchUpStatus();
        if (ret != 0) return ret;
        if (status.retry != 0) {
            if (!allowRetry) return -EAGAIN;
            request.response = {};
            ret = sendCaptureCommand(ta::bytes(request));
            if (ret != 0) {
                return ret;
            }
            if (request.response.needTouchUp == 1) {
                // The second status must succeed, but its retry byte is ignored.
                ret = sendTouchUpStatus();
                if (ret != 0) return ret;
            }
        }
    }

    // Self-calibration and the ordinary 5101 retry are separate stages. Each
    // is bounded to one retry; the final capture does not restart the exchange.
    if (allowRetry && !isTouchReleased() &&
        request.response.result == static_cast<int32_t>(TaResult::CaptureRetry)) {
        request.response = {};
        ret = sendCaptureCommand(ta::bytes(request));
        if (ret != 0) return ret;
    }

    result.resultType = request.response.result;
    // Only ordinary success needs a lift check. Preserve TA guidance and errors.
    result.touchUpTooFast =
            result.resultType == 0 && request.response.ignoreTooFast == 0 && isTouchReleased();
    return 0;
}

int FingerprintEngine::authenticate(uint64_t operationId, uint32_t groupId) {
    const int readyRet = ensureSessionReady();
    if (readyRet != 0) return readyRet;
    auto request = ta::command<ta::AuthenticateCommand>();
    request.groupId = groupId;
    request.operationId = operationId;
    return sendTa(request);
}

int FingerprintEngine::authenticateStart(uint32_t* sampledBrightness) {
    const auto temperature = readTemperature();
    auto request = ta::command<ta::AuthStartCommand>();
    request.startFlag = 1;
    request.temperature = temperature;
    request.brightness = readCurrentBrightness();
    // The TA overwrites the request buffer in place.
    if (sampledBrightness) *sampledBrightness = request.brightness;
    return sendPressCommand(ta::bytes(request));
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

int FingerprintEngine::enumerate(std::vector<int32_t>& fingerIds) {
    fingerIds.clear();
    auto request = ta::command<ta::EnumerateCommand>();
    const int ret = sendTa(request);
    if (ret != 0) return ret;

    const uint32_t count = request.count;
    if (count > request.fingerIds.size()) {
        LOG(ERROR) << "FingerprintEngine: invalid enrollment count: " << count;
        return -1;
    }
    const auto first = request.fingerIds.begin();
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t id = request.fingerIds[i];
        if (id == 0 || id > static_cast<uint32_t>(INT32_MAX)) {
            LOG(ERROR) << "FingerprintEngine: enrollment ID does not fit AIDL int32";
            return -ERANGE;
        }
        if (std::find(first, first + i, id) != first + i) {
            LOG(ERROR) << "FingerprintEngine: duplicate enrollment ID in TA metadata";
            return -EPROTO;
        }
    }
    fingerIds.assign(first, first + count);
    return 0;
}

int FingerprintEngine::remove(uint32_t groupId, uint32_t fingerId) {
    if (fingerId == 0) return -EINVAL;
    auto request = ta::command<ta::RemoveFingerCommand>();
    request.groupId = groupId;
    request.fingerId = fingerId;
    const int ret = sendTa(request);
    if (ret != 0) LOG(WARNING) << "FingerprintEngine: Remove command returned " << ret;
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
    const WorkMode mode = mWorkMode;
    if (mode == WorkMode::Detect) {
        setWorkMode(WorkMode::Idle);
        // Report the touch; the framework decides whether to authenticate.
        mNotify.notifyInteractionDetected();
        if (mContext != nullptr) {
            mContext->perf().mark("detect_notify");
        }
        return 0;
    }
    if (mode != WorkMode::Enroll && mode != WorkMode::Authenticate) return 0;
    if (!mContext || !mContext->device()) return -1;

    auto& device = *mContext->device();
    const auto* config = mContext->config();
    const bool release = config && config->resetGpioPolicy() ==
                                           FingerprintConfig::ResetGpioPolicy::RaiseAndRelease;
    // Attempt LOW on every exit for RaiseAndRelease, even when HIGH fails.
    auto restore = android::base::make_scope_guard([&] {
        if (release && device.setGpioResetValue(0) != 0) {
            LOG(WARNING) << "FingerprintEngine: reset idle restoration failed; retry next press";
        }
    });
    int ret = release ? device.retryResetGpioIdle() : 0;
    if (ret == 0) ret = device.setGpioResetValue(1);
    if (ret != 0) return mode == WorkMode::Enroll ? abortEnroll(ret) : abortAuth(ret);
    return mode == WorkMode::Enroll ? enrollDown() : authenticateDown();
}

CleanupResult FingerprintEngine::cancelAndRestore() {
    mCancelled = true;
    // The TA has to be told as well: an abort that only stops the HAL locally
    // leaves the algorithm in the aborted operation's state, and every later
    // enroll or authenticate touch is rejected.
    auto request = ta::command<ta::CancelCommand>();
    std::lock_guard lock(mCommandMutex);
    CleanupResult result;
    if (!mCancelSent) {
        result.taStatus = sendTaLocked(ta::bytes(request));
        if (result.taStatus == 0) mCancelSent = true;
    }
    // An active worker owns its per-press release, including error exits.
    // With no press in flight, cancellation restores the configured idle level
    // after attempting TA Cancel (resetStatus still reports any GPIO failure).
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
