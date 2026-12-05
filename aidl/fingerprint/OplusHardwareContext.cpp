/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "OplusHardwareContext.h"

#include "CallbackDispatcher.h"
#include "Device.h"
#include "FingerprintConfig.h"
#include "FingerprintEngine.h"
#include "FingerprintNotify.h"
#include "FpCa.h"
#include "OperationWatchdog.h"
#include "QseeCa.h"

#include <android-base/logging.h>
#include <android-base/properties.h>
#include <android-base/scopeguard.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <string_view>
#include <utility>

namespace android::fingerprint {

OplusHardwareContext::OplusHardwareContext() = default;
OplusHardwareContext::~OplusHardwareContext() {
    deinit();
}

int OplusHardwareContext::selectAndStartTa(TaIdentity& identity) {
    mCa = std::make_unique<QseeCa>();
    if (mCa == nullptr) {
        LOG(ERROR) << "OplusHardwareContext: failed to create CA backend";
        return -1;
    }

    // Preserve direct JV startup. Other profiles need an explicit SPI probe.
    if (firmwareInstalled(TaName::UffGx, F_OK) || firmwareInstalled(TaName::UffQcom, F_OK)) {
        // Immutable integration capability tied to the installed SPI firmware,
        // never inferred from product name, Binder version or missing images.
        const auto table = ::android::base::GetProperty("ro.vendor.fingerprint.uff.table", "");
        DiscoveryDialect dialect = DiscoveryDialect::Unknown;
        if (table == "legacy")
            dialect = DiscoveryDialect::Legacy;
        else if (table == "modern")
            dialect = DiscoveryDialect::Modern;
        else if (!table.empty()) {
            LOG(ERROR) << "OplusHardwareContext: unsupported UFF table profile";
            return -EINVAL;
        }
        const int ret = mCa->discover([this] { return mDevice->powerResetForDiscovery(); },
                                      &identity, dialect);
        if (ret != 0) {
            LOG(ERROR) << "OplusHardwareContext: sensor discovery failed: " << ret;
            return ret;
        }
        // The ultrasonic core has a different capture workflow. Never issue
        // optical commands or use cached optical geometry for this image.
        if (identity.image == TaName::UffQcom) {
            LOG(ERROR) << "Ultrasonic fingerprint capture is unsupported";
            return -EOPNOTSUPP;
        }
    }
    const std::string_view ta = taNameToString(identity.image);
    if (!firmwareInstalled(identity.image, F_OK)) {
        LOG(ERROR) << "OplusHardwareContext: Oplus TA " << ta << " is not installed";
        return -1;
    }
    LOG(INFO) << "OplusHardwareContext: loading Oplus TA " << ta;
    if (mCa->startTa(identity.image) != 0) {
        LOG(ERROR) << "OplusHardwareContext: failed to load Oplus TA " << ta;
        (void)mCa->closeTa();
        return -1;
    }
    mTaName = identity.image;
    return 0;
}

void OplusHardwareContext::clearIgnoredPointerLocked() {
    mIgnoredPointerTouch = {};
}

void OplusHardwareContext::retirePendingContactLocked() {
    if (mContact != nullptr) mContact->pending = false;
}

bool OplusHardwareContext::mayRearmPreTouchUireadyLocked(const ContactState& contact) const {
    // Only a completed worker-admitted auth press can authorize another press.
    if (contact.token.operation != mClientGeneration || !contact.workerAdmitted) return false;
    if (mInputPolicy.mode != WorkMode::Authenticate || mInputPolicy.reusePanelReady) return false;
    if (mControl->cleanupRequested || mControl->cleanupRunning) return false;
    return mOperationCancellation == nullptr || !mOperationCancellation->requested();
}

OplusHardwareContext::WakeContactState OplusHardwareContext::classifyWakeLocked(
        const ContactState& contact) {
    if (contact.source != TouchSource::Kernel || mInputPolicy.mode != WorkMode::Authenticate ||
        !mInputPolicy.allowWakeRelease) {
        return WakeContactState::None;
    }
    return mCommon != nullptr && mCommon->hasPendingUiready(contact.token.operation)
                   ? WakeContactState::Ready
                   : WakeContactState::AwaitingUiready;
}

void OplusHardwareContext::withdrawPanelLocked() {
    const auto withdraw = [](const std::shared_ptr<ContactState>& contact) {
        if (contact != nullptr && contact->wake == WakeContactState::Ready) {
            contact->wake = WakeContactState::AwaitingUiready;
        }
    };
    withdraw(mActiveContact);
    if (mContact != mActiveContact) withdraw(mContact);
    if (mCommon != nullptr) mCommon->clearUiready();
}

void OplusHardwareContext::onDeviceEvent(const driver::FingerprintMessage& message) {
    switch (message.event) {
        case driver::E_FP_EVENT_TP_TOUCHDOWN:
            postTouchDown(TouchSource::Kernel);
            break;
        case driver::E_FP_EVENT_TP_TOUCHUP:
            postTouchUp(TouchSource::Kernel);
            break;
        case driver::E_FP_EVENT_UI_READY: {
            std::lock_guard lock(mControl->mutex);
            const bool posted = mCommon != nullptr && mCommon->postUiready(mClientGeneration);
            if (posted) {
                const auto post = [](const std::shared_ptr<ContactState>& contact) {
                    if (contact != nullptr && contact->wake == WakeContactState::AwaitingUiready) {
                        contact->wake = WakeContactState::Ready;
                    }
                };
                post(mActiveContact);
                if (mContact != mActiveContact) post(mContact);
            }
            break;
        }
        case driver::E_FP_EVENT_UI_DISAPPEAR: {
            std::lock_guard lock(mControl->mutex);
            withdrawPanelLocked();
            break;
        }
        default:
            break;
    }
}

void OplusHardwareContext::startWorkThread() {
    if (mWorkThread.joinable()) return;
    {
        std::lock_guard lock(mControl->mutex);
        mControl->running = true;
        mHealth = HardwareHealth::Ready;
    }
    mWorkThread = std::thread(&OplusHardwareContext::workThreadLoop, this);
}

void OplusHardwareContext::stopWorkThread() {
    OperationWatchdog::Scope deadline("OplusHardwareContext: worker shutdown exceeded 30 seconds");
    {
        std::lock_guard lock(mControl->mutex);
        mControl->running = false;
        mControl->setup = SetupState::None;
    }
    mControl->changed.notify_all();
    if (mWorkThread.joinable()) mWorkThread.join();
    std::lock_guard lock(mControl->mutex);
    retirePendingContactLocked();
    mContact.reset();
    mActiveContact.reset();
}

bool OplusHardwareContext::drainedLocked() const {
    return !mControl->touchActive && !mControl->cleanupRequested && !mControl->cleanupRunning &&
           mControl->inputLossHandlers == 0;
}

void OplusHardwareContext::waitForDrainLocked(std::unique_lock<std::mutex>& lock) {
    if (!mControl->drained.wait_for(lock, OperationWatchdog::kDefaultTimeout,
                                    [this] { return drainedLocked(); })) {
        LOG(FATAL) << "OplusHardwareContext: previous operation did not drain within 30 seconds";
        std::abort();
    }
    if (mHealth == HardwareHealth::Unavailable) {
        LOG(FATAL) << "OplusHardwareContext: unavailable hardware reached setup admission";
        std::abort();
    }
}

void OplusHardwareContext::recoverInputLocked(std::unique_lock<std::mutex>& lock) {
    if (mHealth != HardwareHealth::InputResetRequired) return;
    const uint64_t lossRevision = mInputLossRevision;
    lock.unlock();
    const auto cleanup = cleanupHardware();
    requireCleanHardware("input resynchronization", cleanup);
    lock.lock();
    // Setup still owns admission, and Unavailable is never downgraded.
    if (mHealth == HardwareHealth::InputResetRequired && mInputLossRevision == lossRevision) {
        mHealth = HardwareHealth::Ready;
    }
}

void OplusHardwareContext::beginClientOperationSetup(OpticalInputPolicy policy,
                                                     uint64_t contextRevision) {
    std::unique_lock lock(mControl->mutex);
    if (mControl->setup != SetupState::None) {
        LOG(FATAL) << "OplusHardwareContext: nested setup gate";
        std::abort();
    }
    mControl->setup = SetupState::Draining;
    const uint64_t inputRevisionAtEntry = mInputLossRevision;
    clearIgnoredPointerLocked();
    retirePendingContactLocked();
    mContact.reset();
    mNativeInputSeen = false;
    mOperationCancellation.reset();
    const uint64_t previous = mClientGeneration;
    if (++mClientGeneration == 0) ++mClientGeneration;
    // A completed interrupting update must win over an older queued request.
    // Selection and publication share the same lock as updateInputPolicy().
    if (policy.mode == WorkMode::Authenticate &&
        contextRevision != mAuthenticationContextRevision) {
        policy = mAuthenticationPolicy;
    }
    mInputPolicy = policy;
    mPreTouchUireadyAllowed = !policy.reusePanelReady;
    if (mCommon != nullptr) {
        mCommon->beginOperation(previous, mClientGeneration, policy.reusePanelReady);
    }
    waitForDrainLocked(lock);
    // A loss already present at entry can be recovered for this operation.
    // A new loss during drain rejects this setup instead of advertising a
    // healthy client whose common readiness remains canceled forever.
    if (mInputLossRevision == inputRevisionAtEntry) recoverInputLocked(lock);
    waitForDrainLocked(lock);
    mControl->setup = SetupState::Configuring;
}

void OplusHardwareContext::beginOperationSetup() {
    std::unique_lock lock(mControl->mutex);
    if (mControl->setup != SetupState::None) {
        LOG(FATAL) << "OplusHardwareContext: nested setup gate";
        std::abort();
    }
    mControl->setup = SetupState::Draining;
    if (!mControl->touchActive) retirePendingContactLocked();
    waitForDrainLocked(lock);
    recoverInputLocked(lock);
    waitForDrainLocked(lock);
    mControl->setup = SetupState::Configuring;
}

bool OplusHardwareContext::endOperationSetup() {
    bool ready;
    {
        std::lock_guard lock(mControl->mutex);
        if (mControl->setup == SetupState::None) {
            LOG(FATAL) << "OplusHardwareContext: setup gate released without an owner";
            std::abort();
        }
        mControl->setup = SetupState::None;
        ready = mHealth == HardwareHealth::Ready && !mControl->cleanupRequested &&
                !mControl->cleanupRunning;
    }
    mControl->changed.notify_all();
    return ready;
}

void OplusHardwareContext::waitForWorkIdle() {
    std::unique_lock lock(mControl->mutex);
    if (!mControl->touchActive) retirePendingContactLocked();
    waitForDrainLocked(lock);
}

void OplusHardwareContext::updateInputPolicy(OpticalInputPolicy policy) {
    std::lock_guard lock(mControl->mutex);
    mAuthenticationPolicy = policy;
    if (++mAuthenticationContextRevision == 0) ++mAuthenticationContextRevision;
    if (mInputPolicy.mode != WorkMode::Authenticate) return;
    if (mInputPolicy.reusePanelReady && !policy.reusePanelReady) {
        withdrawPanelLocked();
        mPreTouchUireadyAllowed = true;
    }
    // An already-qualified wake contact retains its recorded UP. This policy
    // selects future contacts, not a reinterpretation of a past native edge.
    mInputPolicy = policy;
    // A pending contact has not entered the TA. Refresh its policy without
    // reinterpreting an active contact's past UP or reviving a lifted press.
    if (mContact != nullptr && mContact != mActiveContact && mContact->pending && mContact->down) {
        mContact->wake = classifyWakeLocked(*mContact);
    }
}

uint64_t OplusHardwareContext::authenticationContextRevision() {
    std::lock_guard lock(mControl->mutex);
    return mAuthenticationContextRevision;
}

void OplusHardwareContext::disableUireadyReuse() {
    std::lock_guard lock(mControl->mutex);
    withdrawPanelLocked();  // Does not clear operation cancellation.
    mInputPolicy = {};
    mPreTouchUireadyAllowed = false;
}

void OplusHardwareContext::postTouchDown(TouchSource source, int32_t pointerId) {
    bool accepted;
    {
        std::lock_guard lock(mControl->mutex);
        accepted = postTouchDownLocked(source, pointerId);
    }
    if (accepted) mControl->changed.notify_one();
}

bool OplusHardwareContext::postTouchDownLocked(TouchSource source, int32_t pointerId) {
    const auto drop = [this, source] {
        mPerf.notePost(source, false);
        return false;
    };
    if (!mControl->running) return drop();
    // Deliberate compatibility choice based on the reviewed stock native path:
    // apply the framework flag to pointer callbacks only. This is not strict
    // AIDL parity for a native-touch owner; kernel events still pass the local
    // health, operation, cancellation, and contact checks below.
    if (source == TouchSource::Pointer && mIgnoreFrameworkPointers) {
        if (!mIgnoredPointerTouch.down) {
            mIgnoredPointerTouch = {true, pointerId, mClientGeneration};
        }
        return drop();
    }
    if (mHealth != HardwareHealth::Ready) return drop();
    if (mControl->cleanupRequested || mControl->cleanupRunning ||
        (mOperationCancellation != nullptr && mOperationCancellation->requested())) {
        return drop();
    }
    if (source == TouchSource::Kernel) {
        mNativeInputSeen = true;
        if (mContact != nullptr && mContact->down && mContact->source == TouchSource::Pointer) {
            if (mContact->pending || mContact->workerAdmitted) {
                // Preserve a live pending or worker-owned press and its UP owner.
                mContact->source = source;
                return drop();
            }
            // A retired pointer placeholder must not consume a fresh native DOWN.
            mContact->down = false;
        }
    } else if (mNativeInputSeen) {
        return drop();
    }

    const bool releasedWake = mActiveContact != nullptr && mActiveContact == mContact &&
                              mActiveContact->wake == WakeContactState::ReleasedBeforeUiready;
    const bool releasedPredecessor = mActiveContact != nullptr &&
                                     mActiveContact->token.operation != mClientGeneration &&
                                     !mActiveContact->down;
    if (mContact != nullptr && (mContact->down || mContact->pending)) {
        return drop();
    }
    if (mControl->touchActive && mCore != nullptr && !mCore->isTouchReleased()) {
        if (!releasedWake && !releasedPredecessor) {
            return drop();
        }
        // End only A. Do not clear a panel post that may already belong to B.
        mCore->endContact();
        if (mCommon != nullptr) mCommon->endContact(mActiveContact->token, false);
    }

    bool preTouchReady = false;
    if (mCommon != nullptr && !mInputPolicy.reusePanelReady) {
        preTouchReady = releasedWake && mCommon->retainReadyForHandoff(mActiveContact->token);
        preTouchReady = preTouchReady ||
                        (mPreTouchUireadyAllowed && mCommon->hasPendingUiready(mClientGeneration));
        if (!preTouchReady) mCommon->clearUiready();
        mPreTouchUireadyAllowed = false;
    }
    auto contact = std::make_shared<ContactState>();
    if (++mNextContactSequence == 0) ++mNextContactSequence;
    contact->token = {mClientGeneration, mNextContactSequence};
    contact->source = source;
    contact->pointerId = pointerId;
    contact->wake = classifyWakeLocked(*contact);
    contact->trace = mPerf.notePost(source, true);
    mContact = std::move(contact);
    return true;
}

void OplusHardwareContext::postTouchUp(TouchSource source, int32_t pointerId) {
    std::lock_guard lock(mControl->mutex);
    const bool matchedIgnoredDown = source == TouchSource::Pointer && mIgnoredPointerTouch.down &&
                                    mIgnoredPointerTouch.pointerId == pointerId;
    if (matchedIgnoredDown) {
        mIgnoredPointerTouch = {};
    }
    if (!mControl->running || mContact == nullptr || !mContact->down ||
        mContact->source != source ||
        (source == TouchSource::Pointer &&
         (mNativeInputSeen || mContact->pointerId != pointerId))) {
        // Rearm may have discarded current while A still owns its Finish tail.
        // With no current B, release only the matching older active record.
        if (mControl->running && mControl->touchActive && mContact == nullptr &&
            mActiveContact != nullptr && mCore != nullptr && mActiveContact->down &&
            mActiveContact->token.operation != mClientGeneration &&
            mActiveContact->source == source &&
            (source == TouchSource::Kernel || mActiveContact->pointerId == pointerId)) {
            mActiveContact->down = false;
            mCore->endContact();
            if (mCommon != nullptr) mCommon->endContact(mActiveContact->token, false);
        }
        return;
    }
    mContact->down = false;
    // Pointer equality is exact operation/contact identity here. A pending B's
    // UP cannot borrow A's wake exception while A still owns the command path.
    if (mControl->touchActive && mActiveContact == mContact && mCore != nullptr) {
        if (mActiveContact->wake == WakeContactState::AwaitingUiready) {
            mActiveContact->wake = WakeContactState::ReleasedBeforeUiready;
            mPerf.mark("wake_up_deferred");
            return;
        }
        mCore->endContact();
    }
    // A matched UP withdraws readiness even when its worker already finished
    // or the contact is still pending behind A. Only the wake exception returns early.
    const bool currentOperation = mContact->token.operation == mClientGeneration;
    if (mCommon != nullptr) {
        mCommon->endContact(mContact->token, currentOperation);
    }
    if (mayRearmPreTouchUireadyLocked(*mContact)) {
        mPreTouchUireadyAllowed = true;
    }
    retirePendingContactLocked();
}

ContactToken OplusHardwareContext::activeContactToken() {
    std::lock_guard lock(mControl->mutex);
    return mActiveContact != nullptr ? mActiveContact->token : ContactToken{};
}

bool OplusHardwareContext::wakeContactReleased(ContactToken contact) {
    std::lock_guard lock(mControl->mutex);
    return mActiveContact != nullptr && mActiveContact->token == contact &&
           mActiveContact->wake == WakeContactState::ReleasedBeforeUiready;
}

void OplusHardwareContext::panelReadyConsumed(const PanelReadyTicket& ticket) {
    std::lock_guard lock(mControl->mutex);
    if (mActiveContact != nullptr && mActiveContact->token == ticket.contact &&
        mActiveContact->wake == WakeContactState::Ready && mCommon != nullptr &&
        mCommon->isExposureReady(ticket)) {
        mActiveContact->wake = WakeContactState::None;
    }
}

void OplusHardwareContext::retireWakeContact(ContactToken contact) {
    std::lock_guard lock(mControl->mutex);
    if (mContact != nullptr && mContact->token == contact) {
        mContact->down = false;
        retirePendingContactLocked();
        mPreTouchUireadyAllowed = false;
    }
    if (mCommon != nullptr) mCommon->endContact(contact, false);
}

void OplusHardwareContext::workThreadLoop() {
    const auto control = mControl;
    for (;;) {
        std::unique_lock lock(control->mutex);
        control->changed.wait(lock, [this, &control] {
            // Cleanup bypasses callback fences and a draining setup. Once TA
            // configuration starts, it waits until the owner releases setup;
            // it must not cancel between that owner's Authenticate and Start.
            return !control->running ||
                   (control->cleanupRequested && control->setup != SetupState::Configuring) ||
                   (control->setup == SetupState::None && mContact != nullptr &&
                    mContact->pending && control->feedbackDelivered == control->feedbackIssued);
        });
        if (!control->running) break;
        if (control->cleanupRequested) {
            auto completions = std::move(control->cleanupCompletions);
            control->cleanupCompletions.clear();
            control->cleanupRequested = false;
            control->cleanupRunning = true;
            lock.unlock();
            const auto result = cleanupHardware();
            requireCleanHardware("worker cleanup", result);
            for (auto& completed : completions) completed(result);
            lock.lock();
            // A request arriving during cleanup owns a separate next batch.
            // Keep running true through completion publication and retain it.
            control->cleanupRunning = false;
            lock.unlock();
            control->drained.notify_all();
            continue;
        }
        const bool rejectContact =
                mHealth != HardwareHealth::Ready ||
                (mContact->source == TouchSource::Pointer && mIgnoreFrameworkPointers) ||
                (mOperationCancellation != nullptr && mOperationCancellation->requested()) ||
                mContact->token.operation != mClientGeneration || !mContact->down ||
                mCore == nullptr || mCore->getWorkMode() == WorkMode::Idle;
        if (rejectContact) {
            retirePendingContactLocked();
            continue;
        }
        mContact->pending = false;
        mContact->workerAdmitted = true;
        mActiveContact = mContact;
        control->touchActive = true;
        mCore->beginTouch();
        if (mCommon != nullptr) {
            mCommon->beginContact(mActiveContact->token);
            if (mActiveContact->wake == WakeContactState::AwaitingUiready &&
                mCommon->hasPendingUiready(mActiveContact->token.operation)) {
                mActiveContact->wake = WakeContactState::Ready;
            }
        }
        mPerf.begin(mActiveContact->trace, mActiveContact->token.operation,
                    mActiveContact->token.sequence);
        lock.unlock();
        {
            OperationWatchdog::Scope deadline("OplusHardwareContext: touch exceeded 30 seconds");
            mPerf.mark("worker");
            const int result = mCore->doTouchDownEvent();
            mCore->endTouch();
            mPerf.mark("core");
            mPerf.finish(result);
        }
        lock.lock();
        if (mActiveContact->wake == WakeContactState::ReleasedBeforeUiready) {
            mActiveContact->down = false;
            mActiveContact->pending = false;
        }
        mActiveContact.reset();
        control->touchActive = false;
        if (control->running) {
            const uint64_t ticket = ++control->feedbackIssued;
            // This fence acknowledges callback FIFO progress only. Panel
            // withdrawal remains independently checked by readiness tickets.
            CallbackDispatcher::instance().post([control, ticket] {
                {
                    std::lock_guard acknowledgmentLock(control->mutex);
                    control->feedbackDelivered = std::max(control->feedbackDelivered, ticket);
                }
                control->changed.notify_all();
            });
        }
        lock.unlock();
        control->drained.notify_all();
    }
}

void OplusHardwareContext::setIgnoreDisplayTouches(bool ignore) {
    bool wakeWorker = false;
    {
        std::lock_guard lock(mControl->mutex);
        const bool wasIgnoringPointers = mIgnoreFrameworkPointers;
        mIgnoreFrameworkPointers = ignore;
        if (ignore && mContact != nullptr && mContact->source == TouchSource::Pointer) {
            retirePendingContactLocked();
        }
        if (wasIgnoringPointers && !ignore && mIgnoredPointerTouch.down) {
            const IgnoredPointerState blockedDown = mIgnoredPointerTouch;
            mIgnoredPointerTouch = {};
            if (blockedDown.operation == mClientGeneration &&
                (mControl->setup != SetupState::None ||
                 (mCore != nullptr && mCore->getWorkMode() != WorkMode::Idle))) {
                wakeWorker = postTouchDownLocked(TouchSource::Pointer, blockedDown.pointerId);
            }
        }
    }
    if (wakeWorker) mControl->changed.notify_one();
}

void OplusHardwareContext::setOperationCancellation(
        std::shared_ptr<OperationCancellation> cancellation) {
    std::lock_guard lock(mControl->mutex);
    mOperationCancellation = std::move(cancellation);
}

void OplusHardwareContext::requestCancel(std::function<void(CleanupResult)> completed) {
    {
        std::lock_guard lock(mControl->mutex);
        if (mCore != nullptr) mCore->requestCancel();
        if (mCommon != nullptr) mCommon->cancelUiready();
        clearIgnoredPointerLocked();
        if (completed) mControl->cleanupCompletions.push_back(std::move(completed));
        mControl->cleanupRequested = true;
        retirePendingContactLocked();
        if (mContact != nullptr) {
            mContact->down = false;
        }
    }
    // Never impersonate a callback acknowledgment. Cleanup is its own wake term.
    mControl->changed.notify_all();
}

CleanupResult OplusHardwareContext::cleanupHardware() {
    CleanupResult result;
    if (mCore != nullptr) result = mCore->cancelAndRestore();
    if (mDevice != nullptr) result.touchStatus = mDevice->setTpReportEnabled(false);
    return result;
}

void OplusHardwareContext::requireCleanHardware(const char* operation,
                                                const CleanupResult& result) {
    if (result.ok()) return;
    LOG(ERROR) << "OplusHardwareContext: " << operation << " cleanup failed: ta=" << result.taStatus
               << " report=" << result.touchStatus << " reset=" << result.resetStatus;
    hardwareUnavailable("hardware cleanup failed");
}

[[noreturn]] void OplusHardwareContext::hardwareUnavailable(const char* reason) {
    {
        std::lock_guard lock(mControl->mutex);
        mHealth = HardwareHealth::Unavailable;
        if (mCommon != nullptr) mCommon->cancelUiready();
        if (mContact != nullptr) mContact->pending = false;
    }
    // All synchronous command owners have returned before this boundary. Init
    // and Binder death reconstruct the complete graph; no live TA task escapes.
    LOG(FATAL) << "OplusHardwareContext: " << reason << "; restarting the unavailable HAL";
    std::abort();
}

bool OplusHardwareContext::healthy() {
    std::lock_guard lock(mControl->mutex);
    return mHealth != HardwareHealth::Unavailable;
}

bool OplusHardwareContext::prepareInputLossNotification() {
    std::lock_guard lock(mControl->mutex);
    if (mHealth != HardwareHealth::InputResetRequired || mCore == nullptr) return false;
    mCore->requestCancel();
    // During setup, only its owner may acknowledge failure, after TA cleanup.
    return mControl->setup == SetupState::None;
}

void OplusHardwareContext::onInputEventsLost() {
    FingerprintEngine* core;
    {
        std::lock_guard lock(mControl->mutex);
        ++mControl->inputLossHandlers;
        clearIgnoredPointerLocked();
        retirePendingContactLocked();
        if (mContact != nullptr) {
            mContact->down = false;
        }
        if (mHealth == HardwareHealth::Ready) mHealth = HardwareHealth::InputResetRequired;
        ++mInputLossRevision;
        mInputPolicy = {};
        mPreTouchUireadyAllowed = false;
        if (mCommon != nullptr) mCommon->cancelUiready();
        core = mControl->running ? mCore.get() : nullptr;
    }
    // Local result handling may request cancellation. Never call it under the
    // control lock, and keep native-source authority until operation rearm.
    if (core != nullptr) core->onInputEventsLost();
    {
        std::lock_guard lock(mControl->mutex);
        --mControl->inputLossHandlers;
    }
    // Include the complete local notification in the same drain boundary as
    // capture and cleanup; it cannot later act on a recovered/replaced client.
    mControl->drained.notify_all();
}

bool OplusHardwareContext::claimSession(const void* session) {
    std::lock_guard lock(mSessionMutex);
    if (session == nullptr || mSessionOwner != nullptr) return false;
    mSessionOwner = session;
    setIgnoreDisplayTouches(false);
    return true;
}

bool OplusHardwareContext::ownsSession(const void* session) const {
    std::lock_guard lock(mSessionMutex);
    return session != nullptr && mSessionOwner == session;
}

void OplusHardwareContext::releaseSession(const void* session) {
    std::lock_guard lock(mSessionMutex);
    if (mSessionOwner == session) {
        setIgnoreDisplayTouches(false);
        mSessionOwner = nullptr;
    }
}

int OplusHardwareContext::init() {
    OperationWatchdog::Scope deadline("OplusHardwareContext: initialization exceeded 30 seconds");
    if (mInitialized) {
        return 0;
    }

    auto rollback = ::android::base::make_scope_guard([this] { deinit(); });
    mConfig = std::make_unique<FingerprintConfig>();
    if (mConfig->init() != 0) {
        return -1;
    }

    mCommon = std::make_unique<FingerprintCommon>();

    mDevice = std::make_unique<Device>();
    if (mDevice->open() != 0) {
        LOG(ERROR) << "OplusHardwareContext: failed to open fingerprint device";
        return -1;
    }
    if (mDevice->controlPower(driver::PowerState::On) != 0 || mDevice->reset() != 0) {
        LOG(ERROR) << "OplusHardwareContext: cannot power/reset the fingerprint device";
        return -1;
    }

    TaIdentity identity;
    if (selectAndStartTa(identity) != 0) {
        LOG(ERROR) << "OplusHardwareContext: failed to start TA";
        return -1;
    }

    if (mConfig->taConfigInit(mCa.get(), identity) != 0) {
        LOG(ERROR) << "OplusHardwareContext: TA configuration failed";
        return -1;
    }

    // Arm the HBP low-power path now, before the first screen-off. The normal
    // screen-on report bit is enabled only while an operation is active.
    if (mDevice->setTpEnabled(true) != 0) {
        LOG(WARNING) << "OplusHardwareContext: cannot arm the touch panel low-power path";
    }

    mNotify = std::make_unique<FingerprintNotify>();
    mCore = std::make_unique<FingerprintEngine>(this);
    if (mCore == nullptr) {
        LOG(ERROR) << "OplusHardwareContext: cannot create core";
        return -1;
    }
    mCore->setNotify(mNotify.get());
    if (mCore->init() != 0) {
        LOG(ERROR) << "OplusHardwareContext: core init failed";
        return -1;
    }

    // Provisioning is complete. Apply the TA-owned idle policy before any
    // session can be published; RaiseOnly must retain its existing level.
    if (mConfig->resetGpioPolicy() == FingerprintConfig::ResetGpioPolicy::RaiseAndRelease &&
        mDevice->setGpioResetValue(0) != 0) {
        LOG(ERROR) << "OplusHardwareContext: initial reset-idle release failed";
        return -1;
    }

    // Publish the complete graph before the reader exists. TP/LCD producers
    // are not gated by the sensor's IRQ controls. Registration still must
    // succeed before interrupts, worker admission and service publication.
    if (mDevice->startEventLoop(
                [this](const driver::FingerprintMessage& message) { onDeviceEvent(message); },
                [this] { onInputEventsLost(); }) != 0) {
        LOG(ERROR) << "OplusHardwareContext: failed to start the fingerprint event reader";
        return -1;
    }

    // Arm sensor interrupts after the reader is ready; early TP events remain
    // excluded by the work gate until the worker is started below.
    if (mDevice->setIrqEnabled(true) != 0 || mDevice->setIntr3Enabled(true) != 0) {
        LOG(ERROR) << "OplusHardwareContext: failed to arm the touch interrupts";
        return -1;
    }

    // Started after the interrupts are armed and the core is initialized; a
    // touch that arrives in this last instant is dropped by postTouchDown()
    // rather than dispatched without a core.
    (void)CallbackDispatcher::instance();
    startWorkThread();

    mInitialized = true;
    rollback.Disable();
    LOG(INFO) << "OplusHardwareContext: initialised (TA=" << taNameToString(mTaName) << ")";
    return 0;
}

std::string OplusHardwareContext::describeState() {
    std::string state;
    {
        std::unique_lock lock(mControl->mutex, std::try_to_lock);
        if (!lock.owns_lock()) {
            state = "work_state=busy\n";
        } else {
            state = "worker_active=" + std::to_string(mControl->touchActive) +
                    " pending=" + std::to_string(mContact != nullptr && mContact->pending) +
                    " contact_down=" + std::to_string(mContact != nullptr && mContact->down) +
                    " native_input=" + std::to_string(mNativeInputSeen) +
                    " setup_state=" + std::to_string(static_cast<int>(mControl->setup)) +
                    " cleanup_requested=" + std::to_string(mControl->cleanupRequested) +
                    " cleanup_running=" + std::to_string(mControl->cleanupRunning) +
                    " input_loss_handlers=" + std::to_string(mControl->inputLossHandlers) +
                    " health=" + std::to_string(static_cast<int>(mHealth)) +
                    " ignored_pointer=" + std::to_string(mIgnoreFrameworkPointers) + "\n";
        }
    }
    state += mPerf.describeCounters() + "\n";
    {
        std::unique_lock lock(mSessionMutex, std::try_to_lock);
        state += lock.owns_lock()
                         ? (mSessionOwner != nullptr ? "session=owned\n" : "session=none\n")
                         : "session=busy\n";
    }
    if (mCore != nullptr) {
        state += "mode=" + std::to_string(static_cast<int32_t>(mCore->getWorkMode())) +
                 " canceled=" + std::to_string(mCore->isCancelled()) +
                 " released=" + std::to_string(mCore->isTouchReleased()) +
                 " calibration_ready=" + std::to_string(mCore->calibrationReady()) +
                 " hmac_ready=" + std::to_string(mCore->hmacReady()) + "\n";
    }
    state += "reader_running=" + std::to_string(mDevice != nullptr && mDevice->eventLoopRunning()) +
             "\n";
    if (mDevice != nullptr) state += mDevice->describeInputState();
    return state + CallbackDispatcher::instance().describeState();
}

int OplusHardwareContext::deinit() {
    OperationWatchdog::Scope deadline("OplusHardwareContext: shutdown exceeded 30 seconds");
    if (mDevice != nullptr) {
        mDevice->setIrqEnabled(false);
        mDevice->setIntr3Enabled(false);
        mDevice->setTpEnabled(false);
        mDevice->stopEventLoop();
    }
    if (mCore != nullptr) mCore->requestCancel();
    if (mCommon != nullptr) mCommon->cancelUiready();
    stopWorkThread();
    // No future operation is admitted during graph destruction. Cancel before
    // freeing transport buffers, with the native worker already joined.
    if (mCore != nullptr) (void)mCore->cancel();
    if (mDevice != nullptr) mDevice->close();
    if (mCa != nullptr) mCa->closeTa();
    mCore.reset();
    mNotify.reset();
    mDevice.reset();
    mCommon.reset();
    mCa.reset();
    mConfig.reset();
    mInitialized = false;
    return 0;
}

}  // namespace android::fingerprint
