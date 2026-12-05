/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "FingerprintNotify.h"
#include "FingerprintEngine.h"
#include "OperationWatchdog.h"
#include "OplusHardwareContext.h"
#include "OplusSessionBackend.h"
#include "TaProtocol.h"

namespace android {
namespace fingerprint {

namespace {
// Vendor acquired codes are resolved through the Oplus resource overlay.
// Map the TA common result, not the nested algorithm log or wrapper return.
constexpr int32_t kAlreadyEnrolledVendorCode = 1;
constexpr int32_t kTryAdjustingVendorCode = 2;

struct AcquiredMapping {
    TaResult result;
    AcquiredInfo info;
    int32_t vendorCode = 0;
    bool enrollmentOnly = false;
};
constexpr AcquiredMapping kAcquiredMappings[] = {
        {TaResult::DuplicateSample, AcquiredInfo::VENDOR, kTryAdjustingVendorCode, true},
        {TaResult::AlreadyEnrolled, AcquiredInfo::VENDOR, kAlreadyEnrolledVendorCode, true},
        {TaResult::Partial, AcquiredInfo::PARTIAL},
        {TaResult::Dirty, AcquiredInfo::SENSOR_DIRTY},
        {TaResult::DirtyAlternate, AcquiredInfo::SENSOR_DIRTY},
        {TaResult::DirtyGuide, AcquiredInfo::SENSOR_DIRTY},
        {TaResult::TooFast, AcquiredInfo::TOO_FAST},
        {TaResult::TooFastGuide, AcquiredInfo::TOO_FAST},
        {TaResult::TooFastTransport, AcquiredInfo::TOO_FAST},
        {TaResult::Private5308, AcquiredInfo::UNKNOWN},
        {TaResult::Private5601, AcquiredInfo::UNKNOWN},
        {TaResult::Private5602, AcquiredInfo::UNKNOWN},
        {TaResult::EnrollmentGuide, AcquiredInfo::UNKNOWN},
        {TaResult::PartialGuide, AcquiredInfo::PARTIAL},
        {TaResult::PartialGuideAlternate, AcquiredInfo::PARTIAL},
        {TaResult::Private5606, AcquiredInfo::UNKNOWN},
};
}  // namespace

void FingerprintNotify::attach(OplusSessionBackend* session) {
    std::lock_guard lock(mCallbackMutex);
    mSession = session;
}

template <typename Action>
bool FingerprintNotify::withOperation(Action action) {
    OperationWatchdog::Scope deadline("Fingerprint result handling exceeded 30 seconds");
    std::lock_guard slot(mCallbackMutex);
    if (!mSession) return false;
    std::lock_guard lock(mSession->mNotificationMutex);
    if (mSession->mSealed ||
        (mSession->mOperationPhase != OplusSessionBackend::OperationPhase::Running &&
         mSession->mOperationPhase != OplusSessionBackend::OperationPhase::EnrollmentCommit))
        return false;
    return action(*mSession);
}

bool FingerprintNotify::tryBeginEnrollmentCommit() {
    return withOperation([](auto& session) {
        if (session.mOperationPhase != OplusSessionBackend::OperationPhase::Running) return false;
        session.mOperationPhase = OplusSessionBackend::OperationPhase::EnrollmentCommit;
        return true;
    });
}

bool FingerprintNotify::notifyInputLost() {
    return withOperation([](auto& session) {
        if (session.mOperationPhase == OplusSessionBackend::OperationPhase::EnrollmentCommit ||
            !session.mContext->prepareInputLossNotification())
            return false;
        session.finishOperation();
        session.setTouchReport(false);
        session.emitError(FingerprintError::UNABLE_TO_PROCESS);
        return true;
    });
}

void FingerprintNotify::notifyAcquiredInfo(AcquiredInfo info, int32_t vendorCode,
                                           bool enrollmentOnly) {
    withOperation([=](auto& session) {
        if (enrollmentOnly && session.mContext->core()->getWorkMode() != WorkMode::Enroll)
            return false;
        session.emit([=](auto& callback) { return callback.onAcquired(info, vendorCode); });
        return true;
    });
}

void FingerprintNotify::notifyAcquiredGood() {
    notifyAcquiredInfo(AcquiredInfo::GOOD, 0, false);
}

void FingerprintNotify::notifyError(FingerprintError error) {
    // Only the cleanup owner can acknowledge cancellation.
    if (error == FingerprintError::CANCELED) return;
    withOperation([=](auto& session) {
        session.finishOperation();
        session.setTouchReport(false);
        session.emitError(error);
        return true;
    });
}

void FingerprintNotify::notifyEnrollResult(uint32_t fid, int32_t remaining) {
    withOperation([=](auto& session) {
        if (remaining == 0) {
            session.finishOperation();
            session.setTouchReport(false);
        }
        session.emit([=](auto& callback) {
            return callback.onEnrollmentProgress(static_cast<int32_t>(fid), remaining);
        });
        return true;
    });
}

void FingerprintNotify::notifyAuthResult(uint32_t fid, const TaAuthToken& token) {
    withOperation([&](auto& session) {
        session.onAuthenticationResult(fid, token);
        return true;
    });
}

void FingerprintNotify::notifyInteractionDetected() {
    withOperation([](auto& session) {
        session.finishOperation();
        session.setTouchReport(false);
        session.emit([](auto& callback) { return callback.onInteractionDetected(); });
        return true;
    });
}

void FingerprintNotify::notifyInsufficient() {
    notifyAcquiredInfo(AcquiredInfo::INSUFFICIENT, 0, false);
}

bool FingerprintNotify::checkAcquiredInfo(int32_t code, bool includeEnrollmentHints) {
    const auto result = static_cast<TaResult>(code);
    if (result == TaResult::EnrollmentError) {
        notifyError(FingerprintError::UNABLE_TO_PROCESS);
        return true;
    }
    for (const auto& entry : kAcquiredMappings) {
        if (entry.result == result) {
            if (entry.info == AcquiredInfo::UNKNOWN ||
                (entry.enrollmentOnly && !includeEnrollmentHints)) {
                return false;
            }
            notifyAcquiredInfo(entry.info, entry.vendorCode, entry.enrollmentOnly);
            return true;
        }
    }
    return false;
}

}  // namespace fingerprint
}  // namespace android
