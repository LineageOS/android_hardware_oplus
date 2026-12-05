/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "FingerprintDriverAbi.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace android {
namespace fingerprint {

// Userspace wrapper around /dev/fingerprint_dev.
class Device {
  public:
    using EventCallback = std::function<void(const driver::FingerprintMessage&)>;

    Device() = default;
    ~Device();

    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;

    [[nodiscard]] int open();
    void close();

    int reset();
    // Discovery recovery owns a power/CS cycle, unlike an ordinary reset pulse.
    int powerResetForDiscovery();
    int controlPower(driver::PowerState state);

    int setGpioResetValue(uint32_t value);

    // A failed owned LOW is retried before the next required HIGH. A published
    // match is not contradicted by a later cleanup error.
    int retryResetGpioIdle();
    int lhbmTemperature(int* value);

    // Arms or disarms sensor interrupt lines. TP/LCD notifications can arrive
    // independently, so these controls are not an object-publication barrier.
    int setIrqEnabled(bool enable);
    int setIntr3Enabled(bool enable);

    // Arms the low-power touch path. On the HBP kernel interface this is bit 0
    // of fingerprint_hal; it must be set before the screen turns off.
    int setTpEnabled(bool enable);

    // Enables or disables fingerprint down/up reporting from the normal
    // screen-on touch path. HBP uses bit 1 and retains its low-power arm;
    // fp_enable instead arms/disarms native awake and suspended reporting.
    int setTpReportEnabled(bool enable);

    // Switches the driver to the event transport and starts the reader thread.
    int startEventLoop(EventCallback callback, std::function<void()> eventsLost = {});
    void stopEventLoop();
    bool eventLoopRunning() const { return mRunning; }
    std::string describeInputState() const;

  private:
    enum class TouchBackend {
        Hal,
        LegacyEnable,
        Active,
    };

    struct TouchNode {
        const char* path;
        TouchBackend backend;
    };

    int ioctlSimple(unsigned long request, void* arg = nullptr);

    // Teardown, run from close() before the fd goes away.
    int stopWaitFingerprintEvent();
    int disable();

    // Opens the active touch driver's fingerprint control node. Requires
    // mTpMutex to be held.
    int openTpNodeLocked();

    // Writes the current touch mode bitmask. Requires mTpMutex to be held.
    int writeTpModeLocked();

    // Opens the control node if it is not open yet. Requires mTpMutex.
    bool ensureTpNodeLocked();

    // Applies a mode under a suspend blocker, without excluding touch events.
    // Any failed cleanup, write or release invalidates the cache. Requires mTpMutex.
    int applyTpModeLocked(bool enabled, bool reportEnabled, bool previousEnabled);

    // Clears the panel's pending touch flag.
    int cleanTouchStatus();

    // Prevents suspend during the mode change; incoming touch events can still arrive.
    int holdWakeLock(bool hold);

    // Runs the reader for the transport the driver selected.
    void eventThreadLoop(int32_t transport);
    int openNetlinkSocket();

    // Blocks on the netlink socket the driver unicasts events to.
    void runNetlinkLoop();

    // Blocks on read() while the driver queues events internally instead.
    void runInterruptLoop();
    bool discardNetlinkBacklog();

    // Validates the event payload before invoking the callback.
    void dispatchEvent(const driver::FingerprintMessage& message);
    enum class InputDropReason {
        InvalidNetlinkFrame,
        ShortInterruptFrame,
        InvalidPayloadSize,
        WrongTouchModule,
        WrongDisplayModule,
        Count,
    };
    static const char* inputDropReasonName(InputDropReason reason);
    void countDroppedEvent(InputDropReason reason);

    int mFd = -1;
    int mWakeFd = -1;
    int mNetlinkFd = -1;
    std::atomic<bool> mResetGpioIdlePending{false};

    // Kept open across operations. The touch driver publishes the control node
    // shortly after boot, so the first open retries briefly.
    int mTpFd = -1;
    const TouchNode* mTpNode = nullptr;
    std::mutex mTpMutex;

    // Last successfully applied touch-panel mode.
    bool mTpEnabled = false;
    bool mTpReportEnabled = false;
    bool mTpStateKnown = false;
    std::atomic<bool> mRunning = false;
    std::thread mEventThread;
    EventCallback mCallback;
    std::function<void()> mEventsLost;
    std::array<std::atomic<uint64_t>, static_cast<size_t>(InputDropReason::Count)> mDropCounts{};
};

}  // namespace fingerprint
}  // namespace android
