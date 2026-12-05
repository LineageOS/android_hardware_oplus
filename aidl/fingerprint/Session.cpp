/*
 * Copyright (C) 2020 The Android Open Source Project
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "Session.h"

#include "AuthToken.h"
#include "CallbackDispatcher.h"
#include "OperationWatchdog.h"
#include "OplusSessionBackend.h"

#include <aidl/android/hardware/biometrics/common/BnCancellationSignal.h>
#include <android-base/logging.h>
#include <android/binder_status.h>
#include <thread/Callable.h>

#include <future>
#include <mutex>
#include <utility>

namespace android::fingerprint {
namespace {

using Error = aidl::android::hardware::biometrics::fingerprint::Error;

class DeferredCancellationSignal final
    : public aidl::android::hardware::biometrics::common::BnCancellationSignal {
  public:
    explicit DeferredCancellationSignal(std::shared_ptr<Session::CancellationState> state)
        : mState(std::move(state)) {}

    ndk::ScopedAStatus cancel() override {
        std::shared_ptr<Session::CancellationSignal> target;
        {
            std::lock_guard lock(mMutex);
            mCancelled = true;
            target = mTarget;
        }
        mState->request();
        if (target != nullptr) return target->cancel();
        return ndk::ScopedAStatus::ok();
    }

    bool isCancelled() const {
        std::lock_guard lock(mMutex);
        return mCancelled;
    }

    void attach(std::shared_ptr<Session::CancellationSignal> target) {
        bool cancelNow;
        {
            std::lock_guard lock(mMutex);
            mTarget = std::move(target);
            target = mTarget;
            cancelNow = mCancelled;
        }
        if (cancelNow && target != nullptr) target->cancel();
    }

  private:
    mutable std::mutex mMutex;
    std::shared_ptr<Session::CancellationState> mState;
    bool mCancelled = false;
    std::shared_ptr<Session::CancellationSignal> mTarget;
};

}  // namespace

Session::Session(std::shared_ptr<OplusSessionBackend> backend, std::shared_ptr<Callback> callback)
    : mBackend(std::move(backend)), mCallback(std::move(callback)), mWorker(16) {
    mDeathRecipient = AIBinder_DeathRecipient_new(onClientDeath);
    AIBinder_DeathRecipient_setOnUnlinked(mDeathRecipient, onClientUnlinked);
}

Session::~Session() {
    close();
    if (mDeathRecipient != nullptr) AIBinder_DeathRecipient_delete(mDeathRecipient);
}

binder_status_t Session::linkToDeath(AIBinder* binder) {
    if (binder == nullptr) return STATUS_UNEXPECTED_NULL;
    // Binder owns this cookie until onUnlinked, including a failed link and a
    // death callback racing destruction. Unlink/delete alone does not drain it.
    auto* cookie = new DeathCookie{ref<Session>()};
    return AIBinder_linkToDeath(binder, mDeathRecipient, cookie);
}

bool Session::isClosed() const {
    return mState.load() == State::Closed;
}

void Session::onClientDeath(void* cookie) {
    const auto session = static_cast<DeathCookie*>(cookie)->session.lock();
    if (session != nullptr && !session->isClosed()) {
        LOG(INFO) << "Fingerprint service client died";
        session->close();
    }
}

void Session::onClientUnlinked(void* cookie) {
    delete static_cast<DeathCookie*>(cookie);
}

bool Session::schedule(std::function<void()> operation) {
    if (!acceptsCalls()) {
        return false;
    }
    return mWorker.schedule(aidl::android::hardware::biometrics::Callable::from(
            [this, operation = std::move(operation)]() mutable {
                if (acceptsCalls()) {
                    operation();
                }
            }));
}

void Session::reportError(Error error) {
    auto callback = mCallback;
    auto deliveryClosed = mDeliveryClosed;
    if (callback == nullptr || deliveryClosed->load()) return;
    CallbackDispatcher::instance().post([callback, deliveryClosed, error] {
        if (deliveryClosed->load()) return;
        const auto status = callback->onError(error, 0);
        if (!status.isOk()) {
            LOG(WARNING) << "Session: onError transaction failed: error="
                         << static_cast<int32_t>(error) << " status=" << status.getStatus()
                         << " exception=" << status.getExceptionCode();
        }
    });
}

void Session::postEvent(SessionEvent event) {
    auto callback = mCallback;
    auto deliveryClosed = mDeliveryClosed;
    const bool closing = event.type == SessionEvent::Type::SessionClosed;
    // The backend releases shared hardware before producing this local event.
    // A client may create its replacement from onSessionClosed immediately.
    if (closing) mState.store(State::Closed);
    if (callback == nullptr || (!closing && deliveryClosed->load())) return;

    CallbackDispatcher::instance().post([callback, deliveryClosed, closing,
                                         event = std::move(event)]() mutable {
        if (!closing && deliveryClosed->load()) return;

        ndk::ScopedAStatus status = ndk::ScopedAStatus::ok();
        switch (event.type) {
            case SessionEvent::Type::ChallengeGenerated:
                status = callback->onChallengeGenerated(event.value);
                break;
            case SessionEvent::Type::ChallengeRevoked:
                status = callback->onChallengeRevoked(event.value);
                break;
            case SessionEvent::Type::Acquired:
                status = callback->onAcquired(event.acquiredInfo, event.vendorCode);
                break;
            case SessionEvent::Type::EnrollmentProgress:
                status = callback->onEnrollmentProgress(static_cast<int32_t>(event.fid),
                                                        event.remaining);
                break;
            case SessionEvent::Type::AuthenticationSucceeded:
                status = callback->onAuthenticationSucceeded(static_cast<int32_t>(event.fid),
                                                             fromTaAuthToken(event.token));
                break;
            case SessionEvent::Type::AuthenticationFailed:
                status = callback->onAuthenticationFailed();
                break;
            case SessionEvent::Type::InteractionDetected:
                status = callback->onInteractionDetected();
                break;
            case SessionEvent::Type::Error:
                status = callback->onError(event.error, 0);
                break;
            case SessionEvent::Type::LockoutCleared:
                status = callback->onLockoutCleared();
                break;
            case SessionEvent::Type::LockoutTimed:
                status = callback->onLockoutTimed(event.value);
                break;
            case SessionEvent::Type::LockoutPermanent:
                status = callback->onLockoutPermanent();
                break;
            case SessionEvent::Type::EnrollmentsEnumerated:
                status = callback->onEnrollmentsEnumerated(event.enrollmentIds);
                break;
            case SessionEvent::Type::EnrollmentsRemoved:
                status = callback->onEnrollmentsRemoved(event.enrollmentIds);
                break;
            case SessionEvent::Type::AuthenticatorIdRetrieved:
                status = callback->onAuthenticatorIdRetrieved(event.value);
                break;
            case SessionEvent::Type::AuthenticatorIdInvalidated:
                status = callback->onAuthenticatorIdInvalidated(event.value);
                break;
            case SessionEvent::Type::SessionClosed:
                deliveryClosed->store(true);
                status = callback->onSessionClosed();
                break;
        }
        if (!status.isOk()) {
            LOG(WARNING) << "Session: callback transaction failed: event="
                         << static_cast<int32_t>(event.type) << " status=" << status.getStatus()
                         << " exception=" << status.getExceptionCode();
        }
    });
}

ndk::ScopedAStatus Session::scheduleAndWait(std::function<ndk::ScopedAStatus()> operation) {
    OperationWatchdog::Scope deadline("Session: queued operation exceeded 30 seconds");
    if (!acceptsCalls()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    auto result = std::make_shared<std::promise<ndk::ScopedAStatus>>();
    auto future = result->get_future();
    if (!mWorker.schedule(aidl::android::hardware::biometrics::Callable::from(
                [this, operation = std::move(operation), result]() mutable {
                    if (!acceptsCalls()) {
                        result->set_value(ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE));
                        return;
                    }
                    result->set_value(operation());
                }))) {
        return ndk::ScopedAStatus::fromStatus(STATUS_FAILED_TRANSACTION);
    }
    // Do not return while queued work can still mutate the TA or publish a
    // result for a later framework client. The deadline also covers queue time;
    // recovery ends the process rather than leaving a timed-out task running.
    return future.get();
}

ndk::ScopedAStatus Session::scheduleCancellable(
        std::function<ndk::ScopedAStatus(std::shared_ptr<CancellationState>,
                                         std::shared_ptr<CancellationSignal>*)>
                operation,
        std::shared_ptr<CancellationSignal>* out) {
    if (out == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    if (!acceptsCalls()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }

    auto state = std::make_shared<CancellationState>();
    auto relay = ndk::SharedRefBase::make<DeferredCancellationSignal>(state);
    *out = relay;
    if (!schedule([this, operation = std::move(operation), relay, state]() mutable {
            if (relay->isCancelled()) {
                reportError(Error::CANCELED);
                return;
            }
            std::shared_ptr<CancellationSignal> target;
            const ndk::ScopedAStatus status = operation(state, &target);
            relay->attach(std::move(target));
            if (!status.isOk()) reportError(Error::UNABLE_TO_PROCESS);
        })) {
        relay->cancel();
        reportError(Error::HW_UNAVAILABLE);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Session::generateChallenge() {
    auto backend = mBackend;
    return scheduleAndWait([backend] { return backend->generateChallenge(); });
}

ndk::ScopedAStatus Session::revokeChallenge(int64_t challenge) {
    auto backend = mBackend;
    return scheduleAndWait([backend, challenge] { return backend->revokeChallenge(challenge); });
}

ndk::ScopedAStatus Session::enroll(const aidl::android::hardware::keymaster::HardwareAuthToken& hat,
                                   std::shared_ptr<CancellationSignal>* out) {
    auto backend = mBackend;
    return scheduleCancellable(
            [backend, hat](auto state, auto* signal) {
                return backend->enroll(hat, state, signal);
            },
            out);
}

ndk::ScopedAStatus Session::authenticate(int64_t operationId,
                                         std::shared_ptr<CancellationSignal>* out) {
    if (!acceptsCalls()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    auto backend = mBackend;
    const uint64_t contextRevision = backend->authenticationContextRevision();
    return scheduleCancellable(
            [backend, operationId, contextRevision](auto state, auto* signal) {
                return backend->authenticate(operationId, contextRevision, state, signal);
            },
            out);
}

ndk::ScopedAStatus Session::detectInteraction(std::shared_ptr<CancellationSignal>* out) {
    auto backend = mBackend;
    return scheduleCancellable(
            [backend](auto state, auto* signal) {
                return backend->detectInteraction(state, signal);
            },
            out);
}

ndk::ScopedAStatus Session::enumerateEnrollments() {
    auto backend = mBackend;
    return scheduleAndWait([backend] { return backend->enumerateEnrollments(); });
}

ndk::ScopedAStatus Session::removeEnrollments(const std::vector<int32_t>& enrollmentIds) {
    auto backend = mBackend;
    return scheduleAndWait(
            [backend, enrollmentIds] { return backend->removeEnrollments(enrollmentIds); });
}

ndk::ScopedAStatus Session::getAuthenticatorId() {
    auto backend = mBackend;
    return scheduleAndWait([backend] { return backend->getAuthenticatorId(); });
}

ndk::ScopedAStatus Session::invalidateAuthenticatorId() {
    auto backend = mBackend;
    return scheduleAndWait([backend] { return backend->invalidateAuthenticatorId(); });
}

ndk::ScopedAStatus Session::resetLockout(
        const aidl::android::hardware::keymaster::HardwareAuthToken& hat) {
    auto backend = mBackend;
    return scheduleAndWait([backend, hat] { return backend->resetLockout(hat); });
}

ndk::ScopedAStatus Session::close() {
    State expected = State::Open;
    if (!mState.compare_exchange_strong(expected, State::Closing)) {
        return ndk::ScopedAStatus::ok();
    }
    mDeliveryClosed->store(true);
    ndk::ScopedAStatus status = mBackend != nullptr ? mBackend->close() : ndk::ScopedAStatus::ok();
    // Unpublished construction has no sink and therefore no SessionClosed.
    mState.store(State::Closed);
    return status;
}

ndk::ScopedAStatus Session::onPointerDown(int32_t pointerId, int32_t x, int32_t y, float minor,
                                          float major) {
    if (!acceptsCalls()) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    return mBackend->onPointerDown(pointerId, x, y, minor, major);
}

ndk::ScopedAStatus Session::onPointerUp(int32_t pointerId) {
    if (!acceptsCalls()) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    return mBackend->onPointerUp(pointerId);
}

ndk::ScopedAStatus Session::onUiReady() {
    if (!acceptsCalls()) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    return mBackend->onUiReady();
}

ndk::ScopedAStatus Session::authenticateWithContext(
        int64_t operationId,
        const aidl::android::hardware::biometrics::common::OperationContext& context,
        std::shared_ptr<CancellationSignal>* out) {
    if (!acceptsCalls()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    auto backend = mBackend;
    const uint64_t contextRevision = backend->authenticationContextRevision();
    return scheduleCancellable(
            [backend, operationId, context, contextRevision](auto state, auto* signal) {
                return backend->authenticateWithContext(operationId, context, contextRevision,
                                                        state, signal);
            },
            out);
}

ndk::ScopedAStatus Session::enrollWithContext(
        const aidl::android::hardware::keymaster::HardwareAuthToken& hat,
        const aidl::android::hardware::biometrics::common::OperationContext& context,
        std::shared_ptr<CancellationSignal>* out) {
    auto backend = mBackend;
    return scheduleCancellable(
            [backend, hat, context](auto state, auto* signal) {
                return backend->enrollWithContext(hat, context, state, signal);
            },
            out);
}

ndk::ScopedAStatus Session::detectInteractionWithContext(
        const aidl::android::hardware::biometrics::common::OperationContext& context,
        std::shared_ptr<CancellationSignal>* out) {
    auto backend = mBackend;
    return scheduleCancellable(
            [backend, context](auto state, auto* signal) {
                return backend->detectInteractionWithContext(context, state, signal);
            },
            out);
}

ndk::ScopedAStatus Session::onPointerDownWithContext(
        const aidl::android::hardware::biometrics::fingerprint::PointerContext& context) {
    // This native-touch backend does not consume coordinates. In particular,
    // do not convert arbitrary AIDL floats to integers just to discard them.
    return onPointerDown(context.pointerId, 0, 0, context.minor, context.major);
}

ndk::ScopedAStatus Session::onPointerUpWithContext(
        const aidl::android::hardware::biometrics::fingerprint::PointerContext& context) {
    return onPointerUp(context.pointerId);
}

ndk::ScopedAStatus Session::onContextChanged(
        const aidl::android::hardware::biometrics::common::OperationContext& context) {
    if (!acceptsCalls()) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    return mBackend->onContextChanged(context);
}

ndk::ScopedAStatus Session::onPointerCancelWithContext(
        const aidl::android::hardware::biometrics::fingerprint::PointerContext& context) {
    if (!acceptsCalls()) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    return mBackend->onPointerCancelWithContext(context);
}

ndk::ScopedAStatus Session::setIgnoreDisplayTouches(bool shouldIgnore) {
    if (!acceptsCalls()) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    return mBackend->setIgnoreDisplayTouches(shouldIgnore);
}

}  // namespace android::fingerprint
