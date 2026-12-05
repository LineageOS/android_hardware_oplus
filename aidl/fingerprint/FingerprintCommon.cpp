/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "FingerprintCommon.h"

#include <chrono>

namespace android::fingerprint {

void FingerprintCommon::beginOperation(uint64_t oldGeneration, uint64_t newGeneration,
                                       bool retainReady) {
    {
        std::lock_guard lock(mMutex);
        const bool carry = retainReady && mUireadyPosted && !mUireadyCancelled &&
                           mUireadyGeneration == oldGeneration;
        if (!carry) clearUireadyLocked();
        mOperationGeneration = newGeneration;
        mUireadyGeneration = carry ? newGeneration : 0;
        mUireadyCancelled = false;
        mContact = {};
        mContactEnded = true;
    }
    mCond.notify_all();
}

void FingerprintCommon::beginContact(ContactToken contact) {
    std::lock_guard lock(mMutex);
    mContact = contact;
    mContactEnded = false;
    // Cancellation is reset only by beginOperation, never by a later contact.
}

void FingerprintCommon::endContact(ContactToken contact, bool withdrawReadiness) {
    {
        std::lock_guard lock(mMutex);
        if (mContact == contact) mContactEnded = true;
        if (withdrawReadiness && contact.operation == mOperationGeneration) {
            clearUireadyLocked();
        }
    }
    mCond.notify_all();
}

PanelWaitResult FingerprintCommon::contactStateLocked(ContactToken contact) const {
    if (mUireadyCancelled || contact.operation != mOperationGeneration) {
        return PanelWaitResult::OperationCanceled;
    }
    if (mContactEnded || contact != mContact) return PanelWaitResult::ContactEnded;
    return PanelWaitResult::Ready;
}

PanelWaitResult FingerprintCommon::exposureStateLocked(const PanelReadyTicket& ticket) const {
    const auto state = contactStateLocked(ticket.contact);
    if (state != PanelWaitResult::Ready) return state;
    return mExposureReady && ticket.revision == mReadinessRevision ? PanelWaitResult::Ready
                                                                   : PanelWaitResult::Withdrawn;
}

bool FingerprintCommon::hasPendingUiready(uint64_t operationGeneration) {
    std::lock_guard lock(mMutex);
    return mUireadyPosted && !mUireadyCancelled && mUireadyGeneration == operationGeneration;
}

bool FingerprintCommon::retainReadyForHandoff(ContactToken predecessor) {
    std::lock_guard lock(mMutex);
    if (predecessor.operation != mOperationGeneration || mContact != predecessor ||
        mUireadyCancelled || !mExposureReady) {
        return false;
    }
    // Ending A invalidates its ticket. B still needs its own real DOWN/token;
    // only the unchanged illumination level is carried across this handoff.
    mUireadyPosted = true;
    mUireadyGeneration = predecessor.operation;
    return true;
}

PanelWait FingerprintCommon::waitUiready(int timeoutMs, ContactToken contact) {
    std::unique_lock lock(mMutex);
    const auto posted = [this, contact] {
        return mUireadyPosted && mUireadyGeneration == contact.operation;
    };
    if (!mCond.wait_for(lock, std::chrono::milliseconds(timeoutMs), [this, contact, &posted] {
            return contactStateLocked(contact) != PanelWaitResult::Ready || posted();
        })) {
        return {.result = PanelWaitResult::TimedOut};
    }
    const auto state = contactStateLocked(contact);
    if (state != PanelWaitResult::Ready) return {.result = state};
    mUireadyPosted = false;
    mUireadyGeneration = 0;
    return {.result = PanelWaitResult::Ready, .ticket = {contact, mReadinessRevision}};
}

bool FingerprintCommon::postUiready(uint64_t operationGeneration) {
    {
        std::lock_guard lock(mMutex);
        if (operationGeneration != mOperationGeneration || mUireadyCancelled) return false;
        mUireadyPosted = true;
        mUireadyGeneration = operationGeneration;
        mExposureReady = true;
    }
    mCond.notify_all();
    return true;
}

PanelWaitResult FingerprintCommon::waitCaptureSettle(uint32_t milliseconds,
                                                     const PanelReadyTicket& ticket) {
    std::unique_lock lock(mMutex);
    mCond.wait_for(lock, std::chrono::milliseconds(milliseconds), [this, &ticket] {
        return exposureStateLocked(ticket) != PanelWaitResult::Ready;
    });
    return exposureStateLocked(ticket);
}

bool FingerprintCommon::isExposureReady(const PanelReadyTicket& ticket) {
    std::lock_guard lock(mMutex);
    return exposureStateLocked(ticket) == PanelWaitResult::Ready;
}

void FingerprintCommon::clearUireadyLocked() {
    mUireadyPosted = false;
    mExposureReady = false;
    mUireadyGeneration = 0;
    ++mReadinessRevision;
}

void FingerprintCommon::clearUiready() {
    {
        std::lock_guard lock(mMutex);
        clearUireadyLocked();
    }
    mCond.notify_all();
}

void FingerprintCommon::cancelUiready() {
    {
        std::lock_guard lock(mMutex);
        clearUireadyLocked();
        mUireadyCancelled = true;
    }
    mCond.notify_all();
}

}  // namespace android::fingerprint
