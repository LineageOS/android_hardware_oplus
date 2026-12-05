/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "Device.h"
#include "OperationWatchdog.h"

#include <android-base/logging.h>
#include <android-base/unique_fd.h>
#include <fcntl.h>
#include <linux/netlink.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>

namespace android {
namespace fingerprint {

namespace {
constexpr char kDevicePath[] = "/dev/fingerprint_dev";
// Touch panel switches, in driver preference order. fingerprint_hal is the
// kernel HBP interface: bit 0 arms the low-power path for screen-off and bit 1
// makes the normal touch path emit fingerprint down/up events for screen-on.
// fingerprint_active only arms the low-power path; fp_enable is the legacy
// oplus_touchscreen_v2 node.
constexpr size_t kTpValueSize = 2;
// The touch driver may publish the proc node a little after the HAL starts.
// Open is attempted once per operation window so the first authentication
// does not wait indefinitely for a driver that never comes up.
constexpr int kTpOpenAttempts = 20;
constexpr useconds_t kTpOpenRetryDelayUs = 5 * 1000;
// Timeout used only when the wake descriptor cannot be created; with it the
// reader sleeps until an event or a teardown signal arrives.
constexpr int kEventPollFallbackTimeoutMs = 100;

// One netlink message: the header the kernel prepends to the payload.
struct NetlinkMessage {
    struct nlmsghdr header;
    driver::FingerprintMessage message;
};
static_assert(offsetof(NetlinkMessage, message) == NLMSG_HDRLEN);
static_assert(sizeof(NetlinkMessage) == NLMSG_LENGTH(sizeof(driver::FingerprintMessage)));
}  // namespace

Device::~Device() {
    stopEventLoop();
    close();
}

int Device::ioctlSimple(unsigned long request, void* arg) {
    OperationWatchdog::Scope deadline("Device: driver ioctl exceeded 30 seconds");
    if (mFd < 0) {
        LOG(ERROR) << "Device: no fd is opened";
        return -1;
    }
    if (ioctl(mFd, request, arg) != 0) {
        LOG(ERROR) << "Device: ioctl 0x" << std::hex << request << " failed: " << strerror(errno);
        return -1;
    }
    return 0;
}

int Device::open() {
    mResetGpioIdlePending = false;
    {
        std::lock_guard<std::mutex> lock(mTpMutex);
        mTpStateKnown = false;
        mTpReportEnabled = false;
        mTpNode = nullptr;
    }
    mFd = ::open(kDevicePath, O_RDWR);
    if (mFd < 0) {
        LOG(ERROR) << "Device: cannot open " << kDevicePath << ": " << strerror(errno);
        return -1;
    }
    return 0;
}

int Device::close() {
    if (mFd >= 0) {
        stopWaitFingerprintEvent();
        disable();
        ::close(mFd);
        mFd = -1;
    }
    {
        std::lock_guard<std::mutex> lock(mTpMutex);
        if (mTpFd >= 0) {
            ::close(mTpFd);
            mTpFd = -1;
        }
        mTpNode = nullptr;
        mTpReportEnabled = false;
        mTpStateKnown = false;
    }
    return 0;
}

int Device::stopWaitFingerprintEvent() {
    return ioctlSimple(driver::FP_IOC_STOP_WAIT_INTERRUPT_EVENT);
}

int Device::disable() {
    int ret = ioctlSimple(driver::FP_IOC_DISABLE_IRQ);
    if (ioctlSimple(driver::FP_IOC_EXIT) != 0) {
        ret = -1;
    }
    return ret;
}

int Device::reset() {
    return ioctlSimple(driver::FP_IOC_RESET);
}

int Device::powerResetForDiscovery() {
    return ioctlSimple(driver::FP_IOC_POWER_RESET);
}

int Device::controlPower(driver::PowerState state) {
    return ioctlSimple(state == driver::PowerState::On ? driver::FP_IOC_ENABLE_POWER
                                                       : driver::FP_IOC_DISABLE_POWER);
}

int Device::setGpioResetValue(uint32_t value) {
    const int ret = ioctlSimple(value != 0 ? driver::FP_IOC_RESET_GPIO_CTL_HIGH
                                           : driver::FP_IOC_RESET_GPIO_CTL_LOW);
    if (value == 0) mResetGpioIdlePending = ret != 0;
    return ret;
}

int Device::retryResetGpioIdle() {
    return mResetGpioIdlePending ? setGpioResetValue(0) : 0;
}

int Device::lhbmTemperature(int* value) {
    if (value == nullptr) return -EINVAL;
    int32_t temperature = 0;
    if (ioctl(mFd, driver::FP_IOC_LHBM_TEMPERATURE, &temperature) != 0) {
        return -1;
    }
    *value = temperature;
    return 0;
}

int Device::setIrqEnabled(bool enable) {
    // fp_ioctl() ignores arg for these controls; it neither reads nor writes it.
    return ioctlSimple(enable ? driver::FP_IOC_ENABLE_IRQ : driver::FP_IOC_DISABLE_IRQ);
}

int Device::setIntr3Enabled(bool enable) {
    return ioctlSimple(enable ? driver::FP_IOC_INTR3_ENABLE : driver::FP_IOC_INTR3_DISABLE);
}

int Device::holdWakeLock(bool hold) {
    return ioctlSimple(hold ? driver::FP_IOC_WAKELOCK_TIMEOUT_ENABLE
                            : driver::FP_IOC_WAKELOCK_TIMEOUT_DISABLE);
}

int Device::cleanTouchStatus() {
    return ioctlSimple(driver::FP_IOC_CLEAN_TOUCH_FLAG);
}

int Device::openTpNodeLocked() {
    static constexpr TouchNode kTouchNodes[] = {
            {"/proc/touchpanel/fingerprint_hal", TouchBackend::Hal},
            {"/proc/touchpanel/fp_enable", TouchBackend::LegacyEnable},
            {"/proc/touchpanel/fingerprint_active", TouchBackend::Active},
    };

    int error = ENOENT;
    for (int attempt = 0; attempt < kTpOpenAttempts; ++attempt) {
        bool retryable = true;
        for (const TouchNode& node : kTouchNodes) {
            const int fd = ::open(node.path, O_WRONLY | O_CLOEXEC);
            if (fd >= 0) {
                mTpFd = fd;
                mTpNode = &node;
                LOG(INFO) << "Device: fingerprint control node " << node.path;
                return 0;
            }
            if (errno != ENOENT) {
                error = errno;
                retryable = false;
            }
        }
        if (!retryable || attempt + 1 == kTpOpenAttempts) {
            break;
        }
        usleep(kTpOpenRetryDelayUs);
    }
    mTpNode = nullptr;
    return error;
}

int Device::writeTpModeLocked() {
    if (mTpFd < 0 || mTpNode == nullptr) {
        return -1;
    }

    int mode = mTpEnabled ? 1 : 0;
    if (mTpReportEnabled) {
        if (mTpNode->backend != TouchBackend::Hal) {
            LOG(WARNING) << "Device: " << mTpNode->path
                         << " cannot report screen-on fingerprint touches";
            return -1;
        }
        mode |= 2;
    }

    char value[4] = {};
    const int length = snprintf(value, sizeof(value), "%d", mode);
    ssize_t written = -1;
    int writeError = EINVAL;
    if (length > 0) {
        written = ::write(mTpFd, value, kTpValueSize);
        if (written < 0)
            writeError = errno;
        else if (written != static_cast<ssize_t>(kTpValueSize))
            writeError = EIO;
    }
    if (written == static_cast<ssize_t>(kTpValueSize)) {
        LOG(VERBOSE) << "Device: touch mode " << mode;
        return 0;
    }

    LOG(WARNING) << "Device: cannot set " << mTpNode->path << " (write " << written << "/"
                 << kTpValueSize << " bytes): " << strerror(writeError);
    ::close(mTpFd);
    mTpFd = -1;
    mTpNode = nullptr;
    return -1;
}

bool Device::ensureTpNodeLocked() {
    if (mTpFd >= 0) {
        return true;
    }
    const int openError = openTpNodeLocked();
    if (mTpFd < 0) {
        LOG(WARNING) << "Device: cannot open any fingerprint control node: " << strerror(openError);
        mTpStateKnown = false;
        return false;
    }
    return true;
}

int Device::applyTpModeLocked(bool enabled, bool reportEnabled, bool previousEnabled) {
    const bool previousReport = mTpReportEnabled;
    // The wake lock prevents suspend; it does not exclude incoming touches.
    // Real transitions reset producer touch state before writing the new mode.
    int ret = holdWakeLock(true);
    if (ret == 0) {
        ret = cleanTouchStatus();
    }
    if (ret == 0) {
        mTpEnabled = enabled;
        mTpReportEnabled = reportEnabled;
        ret = writeTpModeLocked();
    }
    const int releaseRet = holdWakeLock(false);
    if (ret == 0) {
        ret = releaseRet;
    }
    if (ret != 0) {
        mTpEnabled = previousEnabled;
        mTpReportEnabled = previousReport;
        mTpStateKnown = false;
        return ret;
    }
    mTpStateKnown = true;
    return 0;
}

int Device::setTpEnabled(bool enable) {
    std::lock_guard<std::mutex> lock(mTpMutex);
    if (mTpStateKnown && mTpEnabled == enable && (enable || !mTpReportEnabled)) {
        return 0;
    }
    if (!ensureTpNodeLocked()) {
        return -1;
    }
    // Disarming the low-power path must not leave screen-on reporting on.
    return applyTpModeLocked(enable, enable && mTpReportEnabled, mTpEnabled);
}

int Device::setTpReportEnabled(bool enable) {
    std::lock_guard<std::mutex> lock(mTpMutex);
    // Resolve the backend before comparing the HBP-only report-bit cache.
    if (!ensureTpNodeLocked()) {
        return -1;
    }

    if (mTpNode->backend == TouchBackend::LegacyEnable) {
        // S3910 selects awake/suspended firmware reporting itself. This node
        // arms the whole operation with 0/1, not the HBP screen-on bitmask.
        // A redundant CLEAN_TOUCH would erase an already admitted DOWN's UP.
        if (mTpStateKnown && mTpEnabled == enable) return 0;
        return applyTpModeLocked(enable, false, mTpEnabled);
    }

    if (mTpStateKnown && mTpReportEnabled == enable) {
        return 0;
    }

    const bool previousEnabled = mTpEnabled;
    if (!mTpEnabled) {
        if (!enable) {
            if (mTpNode->backend == TouchBackend::Hal && !mTpStateKnown) {
                // A failed transition may have changed hardware before the
                // cached state became unknown. Reconcile the HBP mode to off.
                return applyTpModeLocked(false, false, previousEnabled);
            }
            mTpReportEnabled = false;
            return 0;
        }
        // Initial arming may have raced the driver's procfs registration.
        // Enable both bits now so this operation still gets touches.
        mTpEnabled = true;
    }

    if (mTpNode->backend != TouchBackend::Hal && enable) {
        // The initial arm may have picked a legacy node before the driver
        // registered fingerprint_hal. Retry once before giving up.
        ::close(mTpFd);
        mTpFd = -1;
        mTpNode = nullptr;
        const int openError = openTpNodeLocked();
        if (mTpFd < 0) {
            LOG(WARNING) << "Device: cannot open fingerprint_hal: " << strerror(openError);
            mTpEnabled = previousEnabled;
            mTpStateKnown = false;
            return -1;
        }
        if (mTpNode->backend != TouchBackend::Hal) {
            if (mTpNode->backend == TouchBackend::LegacyEnable) {
                return applyTpModeLocked(enable, false, previousEnabled);
            }
            LOG(WARNING) << "Device: screen-on fingerprint reporting is unavailable";
            mTpEnabled = previousEnabled;
            mTpStateKnown = false;
            return -1;
        }
    }

    if (mTpNode->backend != TouchBackend::Hal) {
        // No screen-on report to disable on a low-power-only legacy node.
        mTpReportEnabled = false;
        return 0;
    }

    return applyTpModeLocked(mTpEnabled, enable, previousEnabled);
}

int Device::startEventLoop(EventCallback callback, std::function<void()> eventsLost) {
    if (mFd < 0) {
        return -1;
    }
    // A failed HAL init attempt can be retried with the reader already running.
    if (mRunning) {
        return 0;
    }
    // Ask the driver for its netlink transport, then find out which one it
    // actually took. If the request fails, the internal queue is still a valid
    // transport, so start the reader rather than leaving the HAL without
    // events.
    const int netlinkRet = ioctlSimple(driver::FP_IOC_NETLINK_INIT);
    int32_t transport = driver::FP_DRIVER_INTERRUPT;
    if (ioctl(mFd, driver::FP_IOC_RD_NETLINK_VALUE, &transport) != 0) {
        LOG(ERROR) << "Device: cannot determine the selected event transport";
        return -1;
    }
    if (netlinkRet != 0 && transport != driver::FP_DRIVER_NETLINK) {
        LOG(WARNING) << "Device: netlink init failed; using the internal queue";
    }
    if (transport != driver::FP_DRIVER_NETLINK && transport != driver::FP_DRIVER_INTERRUPT) {
        LOG(ERROR) << "Device: invalid event transport " << transport;
        return -1;
    }

    if (mEventThread.joinable()) stopEventLoop();
    if (transport == driver::FP_DRIVER_NETLINK) {
        mNetlinkFd = openNetlinkSocket();
        if (mNetlinkFd < 0) return -1;
    }

    // Breaks the reader out of poll() at teardown; without it the reader would
    // have to wake on a timer to notice the run flag.
    mWakeFd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (mWakeFd < 0) {
        LOG(WARNING) << "Device: cannot create the wake descriptor: " << strerror(errno);
    }

    mCallback = std::move(callback);
    mEventsLost = std::move(eventsLost);
    mRunning = true;
    mEventThread = std::thread(&Device::eventThreadLoop, this, transport);
    LOG(INFO) << "Device: event loop started (transport " << transport << ")";
    return 0;
}

void Device::stopEventLoop() {
    OperationWatchdog::Scope deadline("Device: event reader shutdown exceeded 30 seconds");
    mRunning = false;
    if (mWakeFd >= 0) {
        const uint64_t value = 1;
        (void)write(mWakeFd, &value, sizeof(value));
    }
    // Wakes a reader blocked in either transport so it can observe the flag.
    if (mFd >= 0) stopWaitFingerprintEvent();
    if (mEventThread.joinable()) {
        mEventThread.join();
    }
    if (mNetlinkFd >= 0) {
        ::close(mNetlinkFd);
        mNetlinkFd = -1;
    }
    if (mWakeFd >= 0) {
        ::close(mWakeFd);
        mWakeFd = -1;
    }
}

void Device::eventThreadLoop(int32_t transport) {
    if (transport == driver::FP_DRIVER_NETLINK) {
        runNetlinkLoop();
    } else {
        runInterruptLoop();
    }
    LOG(INFO) << "Device: event loop finished";
    if (mRunning.exchange(false)) {
        // The framework relies on native input; a registered but dead reader
        // cannot serve requests. Init supervision and Binder death provide a
        // bounded recovery boundary, rather than leaving clients hanging.
        LOG(FATAL) << "Device: fingerprint event transport died unexpectedly";
        std::abort();
    }
}

int Device::openNetlinkSocket() {
    ::android::base::unique_fd fd(
            socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, driver::NETLINKROUTE));
    if (fd.get() < 0) {
        LOG(WARNING) << "Device: event socket failed: " << strerror(errno);
        return -1;
    }

    struct sockaddr_nl local = {};
    local.nl_family = AF_NETLINK;
    local.nl_pid = getpid();
    if (bind(fd.get(), reinterpret_cast<struct sockaddr*>(&local), sizeof(local)) != 0) {
        LOG(WARNING) << "Device: event socket bind failed: " << strerror(errno);
        return -1;
    }

    // The driver only unicasts once it has seen a message from this socket: its
    // receive callback records the sender's port id. Without this registration
    // it drops every event and recv() blocks forever.
    NetlinkMessage registration = {};
    registration.header.nlmsg_len = sizeof(registration);
    registration.header.nlmsg_pid = getpid();

    struct sockaddr_nl kernel = {};
    kernel.nl_family = AF_NETLINK;
    if (sendto(fd.get(), &registration, sizeof(registration), 0,
               reinterpret_cast<struct sockaddr*>(&kernel),
               sizeof(kernel)) != static_cast<ssize_t>(sizeof(registration))) {
        LOG(WARNING) << "Device: event socket registration failed: " << strerror(errno);
        return -1;
    }
    LOG(INFO) << "Device: netlink event reader registered";
    return fd.release();
}

void Device::runNetlinkLoop() {
    const int fd = mNetlinkFd;
    struct pollfd pfds[2] = {};
    pfds[0].fd = fd;
    pfds[0].events = POLLIN;
    nfds_t pollCount = 1;
    if (mWakeFd >= 0) {
        pfds[1].fd = mWakeFd;
        pfds[1].events = POLLIN;
        pollCount = 2;
    }
    // Block until there is work; the timeout only exists for the case where no
    // wake descriptor could be created.
    const int pollTimeout = (mWakeFd >= 0) ? -1 : kEventPollFallbackTimeoutMs;

    while (mRunning) {
        const int ready = poll(pfds, pollCount, pollTimeout);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (mRunning) {
                LOG(WARNING) << "Device: event poll failed: " << strerror(errno);
            }
            break;
        }
        if (ready == 0) {
            continue;
        }
        if (mWakeFd >= 0 && (pfds[1].revents & POLLIN) != 0) {
            break;
        }
        if ((pfds[0].revents & (POLLHUP | POLLNVAL)) != 0) break;
        if ((pfds[0].revents & POLLERR) != 0) {
            int error = 0;
            socklen_t size = sizeof(error);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) != 0 ||
                (error != 0 && error != ENOBUFS)) {
                break;
            }
            if (error == ENOBUFS) {
                if (!discardNetlinkBacklog()) break;
                continue;
            }
        }
        if ((pfds[0].revents & POLLIN) == 0) {
            continue;
        }

        NetlinkMessage received = {};
        struct sockaddr_nl sender = {};
        struct iovec iov = {&received, sizeof(received)};
        struct msghdr msg = {};
        msg.msg_name = &sender;
        msg.msg_namelen = sizeof(sender);
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        const ssize_t length = recvmsg(fd, &msg, MSG_DONTWAIT);
        if (length < 0) {
            if (errno == ENOBUFS) {
                if (!discardNetlinkBacklog()) break;
                continue;
            }
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            if (mRunning) {
                LOG(WARNING) << "Device: event read failed: " << strerror(errno);
            }
            break;
        }
        if (length != static_cast<ssize_t>(sizeof(received)) ||
            (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) != 0 || msg.msg_namelen != sizeof(sender) ||
            sender.nl_family != AF_NETLINK || sender.nl_pid != 0 ||
            received.header.nlmsg_pid != 0 || received.header.nlmsg_len != sizeof(received)) {
            countDroppedEvent(InputDropReason::InvalidNetlinkFrame);
            continue;
        }
        dispatchEvent(received.message);
    }
}

bool Device::discardNetlinkBacklog() {
    // A queue overflow may lose a release or UI transition. Do not combine the
    // surviving old frames with the next operation. Drain without blocking,
    // invalidate the current press, then keep the registered socket alive.
    constexpr int kMaxDrainMessages = 256;
    NetlinkMessage discarded = {};
    for (int count = 0; count < kMaxDrainMessages && mRunning; ++count) {
        const ssize_t length = recv(mNetlinkFd, &discarded, sizeof(discarded), MSG_DONTWAIT);
        if (length < 0) {
            if (errno == EINTR || errno == ENOBUFS) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) return false;
            LOG(WARNING) << "Device: input queue overflow; retiring the current operation";
            if (mEventsLost) mEventsLost();
            return true;
        }
        if (length == 0) return false;
    }
    // Distinguish a queue that became empty on exactly the final allowed read
    // from one that is still continuously flooded.
    for (int retry = 0; retry < 8 && mRunning; ++retry) {
        const ssize_t length = recv(mNetlinkFd, &discarded, sizeof(discarded), MSG_DONTWAIT);
        if (length < 0 && errno == EINTR) continue;
        if (length < 0 && errno == ENOBUFS) continue;
        if (length < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            LOG(WARNING) << "Device: input queue overflow; retiring the current operation";
            if (mEventsLost) mEventsLost();
            return true;
        }
        break;
    }
    // A continuously flooded queue cannot establish a clean event boundary.
    LOG(ERROR) << "Device: cannot resynchronize the fingerprint event queue";
    return !mRunning;
}

void Device::runInterruptLoop() {
    unsigned int interruptedReads = 0;
    while (mRunning) {
        driver::FingerprintMessage message = {};
        const ssize_t length = read(mFd, &message, sizeof(message));
        if (length == 0) break;
        if (length < 0) {
            if (errno == EINTR) {
                continue;
            }
            // This private fp_driver converts wait_event_interruptible's
            // interruption into literal -2 instead of -ERESTARTSYS. Only this
            // /dev/fingerprint_dev fallback has that contract. Bound retries
            // so a persistent missing-resource error cannot spin forever.
            if (errno == ENOENT && ++interruptedReads <= 8) {
                usleep(5'000);
                continue;
            }
            if (mRunning) {
                LOG(WARNING) << "Device: event read failed: " << strerror(errno);
            }
            break;
        }
        if (length != static_cast<ssize_t>(sizeof(message))) {
            countDroppedEvent(InputDropReason::ShortInterruptFrame);
            continue;
        }
        interruptedReads = 0;
        dispatchEvent(message);
    }
}

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic error "-Wmisleading-indentation"
#pragma clang diagnostic error "-Wunreachable-code"
#endif
void Device::dispatchEvent(const driver::FingerprintMessage& message) {
    if (message.inSize < 0 || message.outSize < 0 ||
        message.inSize > static_cast<int32_t>(driver::MAX_MESSAGE_SIZE) ||
        message.outSize > static_cast<int32_t>(driver::MAX_MESSAGE_SIZE)) {
        countDroppedEvent(InputDropReason::InvalidPayloadSize);
        return;
    }
    switch (message.event) {
        case driver::E_FP_EVENT_TP_TOUCHDOWN:
        case driver::E_FP_EVENT_TP_TOUCHUP:
            if (message.module != driver::E_FP_TP) {
                countDroppedEvent(InputDropReason::WrongTouchModule);
                return;
            }
            break;
        case driver::E_FP_EVENT_UI_READY:
        case driver::E_FP_EVENT_UI_DISAPPEAR:
            if (message.module != driver::E_FP_LCD) {
                countDroppedEvent(InputDropReason::WrongDisplayModule);
                return;
            }
            break;
        default:
            break;
    }
    if (mCallback) {
        mCallback(message);
    }
}
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

const char* Device::inputDropReasonName(InputDropReason reason) {
    switch (reason) {
        case InputDropReason::InvalidNetlinkFrame:
            return "invalid_netlink_frame";
        case InputDropReason::ShortInterruptFrame:
            return "short_interrupt_frame";
        case InputDropReason::InvalidPayloadSize:
            return "invalid_payload_size";
        case InputDropReason::WrongTouchModule:
            return "wrong_touch_module";
        case InputDropReason::WrongDisplayModule:
            return "wrong_display_module";
        case InputDropReason::Count:
            break;
    }
    return "unknown";
}

void Device::countDroppedEvent(InputDropReason reason) {
    mDropCounts[static_cast<size_t>(reason)].fetch_add(1, std::memory_order_relaxed);
}

std::string Device::describeInputState() const {
    std::string state = "input_drops=";
    for (size_t i = 0; i < mDropCounts.size(); ++i) {
        if (i != 0) state += ',';
        state += inputDropReasonName(static_cast<InputDropReason>(i));
        state += '=' + std::to_string(mDropCounts[i].load(std::memory_order_relaxed));
    }
    return state + '\n';
}

}  // namespace fingerprint
}  // namespace android
