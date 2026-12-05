/*
 * Copyright (C) 2020 The Android Open Source Project
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <aidl/android/hardware/biometrics/common/ICancellationSignal.h>
#include <aidl/android/hardware/biometrics/common/OperationContext.h>
#include <aidl/android/hardware/biometrics/fingerprint/BnSession.h>
#include <aidl/android/hardware/biometrics/fingerprint/ISessionCallback.h>
#include <aidl/android/hardware/biometrics/fingerprint/PointerContext.h>
#include <aidl/android/hardware/keymaster/HardwareAuthToken.h>
#include <android/binder_ibinder.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "OperationCancellation.h"
#include "thread/WorkerThread.h"

namespace android::fingerprint {

class OplusSessionBackend;

// Thin AIDL V3 adapter. Session state and Oplus operation policy are delegated
// to OplusSessionBackend; this class owns the framework-facing Binder surface.
class Session final : public aidl::android::hardware::biometrics::fingerprint::BnSession {
  public:
    using Callback = aidl::android::hardware::biometrics::fingerprint::ISessionCallback;
    using CancellationSignal = aidl::android::hardware::biometrics::common::ICancellationSignal;
    using CallbackInvocation = std::function<ndk::ScopedAStatus(Callback&)>;
    using Error = aidl::android::hardware::biometrics::fingerprint::Error;
    using HardwareAuthToken = aidl::android::hardware::keymaster::HardwareAuthToken;
    using OperationContext = aidl::android::hardware::biometrics::common::OperationContext;
    using PointerContext = aidl::android::hardware::biometrics::fingerprint::PointerContext;

    Session(std::shared_ptr<OplusSessionBackend> backend, std::shared_ptr<Callback> callback);
    ~Session() override;

    binder_status_t linkToDeath(AIBinder* binder);
    bool isClosed() const;
    void postCallback(CallbackInvocation invoke, bool closing = false);

    ndk::ScopedAStatus generateChallenge() override;
    ndk::ScopedAStatus revokeChallenge(int64_t challenge) override;
    ndk::ScopedAStatus enroll(const HardwareAuthToken& hat,
                              std::shared_ptr<CancellationSignal>* out) override;
    ndk::ScopedAStatus authenticate(int64_t operationId,
                                    std::shared_ptr<CancellationSignal>* out) override;
    ndk::ScopedAStatus detectInteraction(std::shared_ptr<CancellationSignal>* out) override;
    ndk::ScopedAStatus enumerateEnrollments() override;
    ndk::ScopedAStatus removeEnrollments(const std::vector<int32_t>& enrollmentIds) override;
    ndk::ScopedAStatus getAuthenticatorId() override;
    ndk::ScopedAStatus invalidateAuthenticatorId() override;
    ndk::ScopedAStatus resetLockout(const HardwareAuthToken& hat) override;
    ndk::ScopedAStatus close() override;
    ndk::ScopedAStatus onPointerDown(int32_t pointerId, int32_t x, int32_t y, float minor,
                                     float major) override;
    ndk::ScopedAStatus onPointerUp(int32_t pointerId) override;
    ndk::ScopedAStatus onUiReady() override;
    ndk::ScopedAStatus authenticateWithContext(int64_t operationId, const OperationContext& context,
                                               std::shared_ptr<CancellationSignal>* out) override;
    ndk::ScopedAStatus enrollWithContext(const HardwareAuthToken& hat,
                                         const OperationContext& context,
                                         std::shared_ptr<CancellationSignal>* out) override;
    ndk::ScopedAStatus detectInteractionWithContext(
            const OperationContext& context, std::shared_ptr<CancellationSignal>* out) override;
    ndk::ScopedAStatus onPointerDownWithContext(const PointerContext& context) override;
    ndk::ScopedAStatus onPointerUpWithContext(const PointerContext& context) override;
    ndk::ScopedAStatus onContextChanged(const OperationContext& context) override;
    ndk::ScopedAStatus onPointerCancelWithContext(const PointerContext& context) override;
    ndk::ScopedAStatus setIgnoreDisplayTouches(bool shouldIgnore) override;

  private:
    enum class State { Open, Closing, Closed };
    struct DeathCookie {
        std::weak_ptr<Session> session;
    };
    static void onClientDeath(void* cookie);
    static void onClientUnlinked(void* cookie);
    bool acceptsCalls() const { return mState.load() == State::Open; }
    bool schedule(std::function<void()> operation);
    ndk::ScopedAStatus scheduleAndWait(std::function<ndk::ScopedAStatus()> operation);
    ndk::ScopedAStatus scheduleCancellable(
            std::function<ndk::ScopedAStatus(std::shared_ptr<OperationCancellation>)> operation,
            std::shared_ptr<CancellationSignal>* out);
    void reportError(Error error);

    std::shared_ptr<OplusSessionBackend> mBackend;
    std::shared_ptr<Callback> mCallback;
    AIBinder_DeathRecipient* mDeathRecipient = nullptr;
    std::shared_ptr<std::atomic<bool>> mDeliveryClosed = std::make_shared<std::atomic<bool>>(false);
    std::atomic<State> mState{State::Open};
    aidl::android::hardware::biometrics::WorkerThread mWorker;
};

}  // namespace android::fingerprint
