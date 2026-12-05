/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "FingerprintCommon.h"
#include "FingerprintDriverAbi.h"
#include "FpTypes.h"
#include "OperationCancellation.h"
#include "PerfTrace.h"

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace android::fingerprint {

struct OpticalInputPolicy {
    WorkMode mode = WorkMode::Idle;
    bool reusePanelReady = false;
    bool allowWakeRelease = false;
};

class Device;
struct TaIdentity;
class FpCa;
class FingerprintConfig;
class FingerprintNotify;
class FingerprintEngine;

// Process-wide device/TA owner. Session setup and the native capture worker
// share one admission lock; that lock is never held across a trusted command.
class OplusHardwareContext {
  public:
    OplusHardwareContext();
    ~OplusHardwareContext();
    OplusHardwareContext(const OplusHardwareContext&) = delete;
    OplusHardwareContext& operator=(const OplusHardwareContext&) = delete;

    int init();
    void deinit();
    void waitForWorkIdle();
    void beginOperationSetup();
    void beginClientOperationSetup(OpticalInputPolicy policy, uint64_t contextRevision = 0);
    bool endOperationSetup();

    void postTouchDown(TouchSource source, int32_t pointerId = 0);
    void postTouchUp(TouchSource source, int32_t pointerId = 0);
    ContactToken activeContactToken();
    void retireWakeContact(ContactToken contact);
    bool wakeContactReleased(ContactToken contact);
    void panelReadyConsumed(const PanelReadyTicket& ticket);
    void setIgnoreDisplayTouches(bool ignore);
    void setOperationCancellation(std::shared_ptr<OperationCancellation> cancellation);

    // Publish cancellation without blocking Binder on QSEE. Completion runs on
    // the native worker after all three cleanup effects have been attempted.
    void requestCancel(std::function<void(CleanupResult)> completed = {});
    CleanupResult cleanupHardware();
    void requireCleanHardware(const char* operation, const CleanupResult& result);
    [[noreturn]] void hardwareUnavailable(const char* reason);
    bool healthy();

    // Input-loss reporting is inside the drain boundary. The setup owner
    // reports a configuring failure after cleanup; an admitted save is exempt.
    bool prepareInputLossNotification();

    bool claimSession(const void* session);
    bool ownsSession(const void* session) const;
    void releaseSession(const void* session);
    void updateInputPolicy(OpticalInputPolicy policy);
    uint64_t authenticationContextRevision();
    void disableUireadyReuse();

    FpCa* ca() const { return mCa.get(); }
    Device* device() const { return mDevice.get(); }
    FingerprintCommon* common() const { return mCommon.get(); }
    FingerprintConfig* config() const { return mConfig.get(); }
    FingerprintNotify* notify() const { return mNotify.get(); }
    FingerprintEngine* core() const { return mCore.get(); }
    PerfTrace& perf() { return mPerf; }
    TaName selectedTa() const { return mTaName; }
    std::string describeState();

  private:
    int selectAndStartTa(TaIdentity& identity);
    void onDeviceEvent(const driver::FingerprintMessage& message);
    void onInputEventsLost();
    void startWorkThread();
    void stopWorkThread();
    void workThreadLoop();

    enum class HardwareHealth { Ready, InputResetRequired, Unavailable };
    enum class SetupState { None, Draining, Configuring };
    enum class WakeContactState { None, AwaitingUiready, Ready, ReleasedBeforeUiready };
    struct ContactState {
        ContactToken token;
        bool down = true;
        bool pending = true;

        // A pending touch can be retired before it reaches the hardware worker.
        bool workerAdmitted = false;
        TouchSource source = TouchSource::Kernel;
        int32_t pointerId = 0;
        WakeContactState wake = WakeContactState::None;
        PerfTrace::Post trace;
    };
    struct IgnoredPointerState {
        bool down = false;
        int32_t pointerId = 0;
        uint64_t operation = 0;
    };

    // Independent facts, one wait predicate. Cleanup may be requested while a
    // previous batch runs, and must never wait for a callback acknowledgment.
    struct WorkerControl {
        std::mutex mutex;
        std::condition_variable changed;
        std::condition_variable drained;
        bool running = false;
        SetupState setup = SetupState::None;
        bool touchActive = false;
        bool cleanupRequested = false;
        bool cleanupRunning = false;
        size_t inputLossHandlers = 0;
        std::vector<std::function<void(CleanupResult)>> cleanupCompletions;
        uint64_t feedbackIssued = 0;
        uint64_t feedbackDelivered = 0;
    };
    bool drainedLocked() const;
    void waitForDrainLocked(std::unique_lock<std::mutex>& lock);
    void recoverInputLocked(std::unique_lock<std::mutex>& lock);
    void withdrawPanelLocked();
    void setContactWakeLocked(WakeContactState from, WakeContactState to);
    void retirePendingContactLocked();
    bool mayRearmPreTouchUireadyLocked(const ContactState& contact) const;
    bool postTouchDownLocked(TouchSource source, int32_t pointerId);
    WakeContactState classifyWakeLocked(const ContactState& contact);

    std::unique_ptr<FpCa> mCa;
    std::unique_ptr<Device> mDevice;
    std::unique_ptr<FingerprintCommon> mCommon;
    std::unique_ptr<FingerprintConfig> mConfig;
    std::unique_ptr<FingerprintNotify> mNotify;
    std::unique_ptr<FingerprintEngine> mCore;
    PerfTrace mPerf;
    TaName mTaName = TaName::UffJv;
    bool mInitialized = false;

    std::thread mWorkThread;

    // Callback fences hold this record, never the context or a Session.
    std::shared_ptr<WorkerControl> mControl = std::make_shared<WorkerControl>();
    HardwareHealth mHealth = HardwareHealth::Ready;
    uint64_t mInputLossRevision = 0;
    OpticalInputPolicy mInputPolicy;

    // Context updates accepted after a queued authentication's revision win
    // over that request's initial parcelable when setup eventually rearms.
    OpticalInputPolicy mAuthenticationPolicy;
    uint64_t mAuthenticationContextRevision = 0;
    bool mPreTouchUireadyAllowed = false;
    bool mNativeInputSeen = false;  // Operation-wide, not reset by contact retirement.
    // Compatibility choice, not strict AIDL parity: framework ignore gates
    // pointer callbacks only; native driver events use the HAL-owned path.
    bool mIgnoreFrameworkPointers = false;
    IgnoredPointerState mIgnoredPointerTouch;
    std::shared_ptr<OperationCancellation> mOperationCancellation;
    uint64_t mClientGeneration = 0;
    uint64_t mNextContactSequence = 0;

    // Usually these alias. During a released-A/new-DOWN-B handoff they retain
    // separate records until A finishes. There is at most one pending B.
    std::shared_ptr<ContactState> mContact;
    std::shared_ptr<ContactState> mActiveContact;
    mutable std::mutex mSessionMutex;
    const void* mSessionOwner = nullptr;
};

}  // namespace android::fingerprint
