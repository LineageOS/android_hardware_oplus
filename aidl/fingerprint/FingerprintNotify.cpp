/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "FingerprintNotify.h"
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

void FingerprintNotify::setNotify(Callback callback) {
    std::lock_guard lock(mCallbackMutex);
    mCallback = std::move(callback);
}

bool FingerprintNotify::emit(const FingerprintMsg& message) {
    // Keep the slot locked through synchronous local result/storage/cleanup.
    // close() detaches under this lock before the raw session can be destroyed.
    // External Binder transactions run asynchronously on CallbackDispatcher.
    std::lock_guard lock(mCallbackMutex);
    return mCallback ? mCallback(message) : false;
}

bool FingerprintNotify::tryBeginEnrollmentCommit() {
    FingerprintMsg message;
    message.type = FingerprintMsg::Type::BeginEnrollmentCommit;
    return emit(message);
}

bool FingerprintNotify::notifyInputLost() {
    FingerprintMsg message;
    message.type = FingerprintMsg::Type::InputLost;
    return emit(message);
}

void FingerprintNotify::notifyAcquiredInfo(AcquiredInfo info, int32_t vendorCode,
                                           bool enrollmentOnly) {
    FingerprintMsg message;
    message.type = FingerprintMsg::Type::Acquired;
    message.acquiredInfo = info;
    message.vendorCode = vendorCode;
    message.enrollmentOnly = enrollmentOnly;
    emit(message);
}

void FingerprintNotify::notifyAcquiredGood() {
    notifyAcquiredInfo(AcquiredInfo::GOOD, 0, false);
}

void FingerprintNotify::notifyError(FingerprintError error) {
    FingerprintMsg message;
    message.type = FingerprintMsg::Type::Error;
    message.error = error;
    emit(message);
}

void FingerprintNotify::notifyEnrollResult(uint32_t fid, int32_t remaining) {
    FingerprintMsg message;
    message.type = FingerprintMsg::Type::EnrollmentProgress;
    message.fid = fid;
    message.remaining = remaining;
    emit(message);
}

void FingerprintNotify::notifyAuthResult(uint32_t fid,
                                         const std::array<uint8_t, kHwAuthTokenSize>& token) {
    FingerprintMsg message;
    message.type = FingerprintMsg::Type::Authenticated;
    message.fid = fid;
    message.token = token;
    emit(message);
}

void FingerprintNotify::notifyInteractionDetected() {
    FingerprintMsg message;
    message.type = FingerprintMsg::Type::InteractionDetected;
    emit(message);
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
