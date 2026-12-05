/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace android {
namespace fingerprint {

// Host ownership of one accepted press. The driver does not supply these IDs.
struct ContactToken {
    uint64_t operation = 0;
    uint64_t sequence = 0;
    bool operator==(const ContactToken&) const = default;
};

enum class PanelWaitResult { Ready, TimedOut, ContactEnded, Withdrawn, OperationCanceled };

struct PanelReadyTicket {
    ContactToken contact;
    uint64_t revision = 0;
};

struct PanelWait {
    PanelWaitResult result = PanelWaitResult::TimedOut;
    PanelReadyTicket ticket;
};

// UI-ready handshake shared by the core and the optical path.
class FingerprintCommon {
  public:
    FingerprintCommon() = default;

    // Rearm before setup drains its predecessor, so events received during
    // setup belong to the new operation without reviving the old capture.
    void beginOperation(uint64_t oldGeneration, uint64_t newGeneration, bool retainReady);
    void beginContact(ContactToken contact);
    void endContact(ContactToken contact, bool withdrawReadiness);
    PanelWait waitUiready(int timeoutMs, ContactToken contact);

    // Reports whether an unconsumed UI_READY belongs to this operation. The
    // event source has no native request ID; this is the HAL's ownership fence.
    bool hasPendingUiready(uint64_t operationGeneration);

    // Only a genuine successor DOWN may transfer a released predecessor's
    // still-valid panel level, even if its READY event was already consumed.
    bool retainReadyForHandoff(ContactToken predecessor);

    // The selected TA's settling interval after UI_READY. Finger lift, cancel
    // and teardown interrupt the wait; a late UI_READY cannot undo cancellation.
    PanelWaitResult waitCaptureSettle(uint32_t milliseconds, const PanelReadyTicket& ticket);

    // Level validity for an exposure admitted after the initial event was
    // consumed. DISAPPEAR withdraws it without canceling a wait for fresh READY.
    bool isExposureReady(const PanelReadyTicket& ticket);

    // Signals the UI-ready wait for the operation currently receiving events.
    bool postUiready(uint64_t operationGeneration);

    // Drops a posted UI-ready event without clearing a pending cancellation.
    // Used when the panel reports that the overlay/HBM has gone away.
    void clearUiready();

    // Wakes a pending waitUiready and makes it fail. Used when an operation is
    // cancelled or the HAL is shutting down, so a capture waiting for the UI
    // does not keep the worker busy.
    void cancelUiready();

  private:
    PanelWaitResult contactStateLocked(ContactToken contact) const;
    PanelWaitResult exposureStateLocked(const PanelReadyTicket& ticket) const;
    void clearUireadyLocked();
    std::mutex mMutex;
    std::condition_variable mCond;
    bool mUireadyPosted = false;
    bool mUireadyCancelled = false;
    bool mExposureReady = false;
    uint64_t mReadinessRevision = 0;
    uint64_t mUireadyGeneration = 0;
    uint64_t mOperationGeneration = 0;
    ContactToken mContact;
    bool mContactEnded = true;
};

}  // namespace fingerprint
}  // namespace android
