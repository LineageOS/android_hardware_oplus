/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <sys/ioctl.h>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace android {
namespace fingerprint {
namespace driver {

// Interface facts re-expressed from (not including/copying) the Oplus UFF
// fingerprint driver's private fp_driver.h and fp_driver.c::fp_ioctl(). Those
// kernel files are GPL-2.0-only. Keep the ioctl encodings, even where the driver
// writes an int through arg despite declaring the command with _IO.
constexpr unsigned char FP_IOC_MAGIC = 'O';
constexpr unsigned long FP_IOC_EXIT = _IO(FP_IOC_MAGIC, 1);
constexpr unsigned long FP_IOC_RESET = _IO(FP_IOC_MAGIC, 2);
constexpr unsigned long FP_IOC_ENABLE_IRQ = _IO(FP_IOC_MAGIC, 3);
constexpr unsigned long FP_IOC_DISABLE_IRQ = _IO(FP_IOC_MAGIC, 4);
constexpr unsigned long FP_IOC_ENABLE_POWER = _IO(FP_IOC_MAGIC, 7);
constexpr unsigned long FP_IOC_DISABLE_POWER = _IO(FP_IOC_MAGIC, 8);
constexpr unsigned long FP_IOC_POWER_RESET = _IO(FP_IOC_MAGIC, 17);
constexpr unsigned long FP_IOC_WAKELOCK_TIMEOUT_ENABLE = _IO(FP_IOC_MAGIC, 18);
constexpr unsigned long FP_IOC_WAKELOCK_TIMEOUT_DISABLE = _IO(FP_IOC_MAGIC, 19);
constexpr unsigned long FP_IOC_CLEAN_TOUCH_FLAG = _IO(FP_IOC_MAGIC, 20);
constexpr unsigned long FP_IOC_STOP_WAIT_INTERRUPT_EVENT = _IO(FP_IOC_MAGIC, 23);
constexpr unsigned long FP_IOC_RESET_GPIO_CTL_LOW = _IO(FP_IOC_MAGIC, 25);
constexpr unsigned long FP_IOC_RESET_GPIO_CTL_HIGH = _IO(FP_IOC_MAGIC, 26);
constexpr unsigned long FP_IOC_NETLINK_INIT = _IO(FP_IOC_MAGIC, 29);
constexpr unsigned long FP_IOC_RD_NETLINK_VALUE = _IO(FP_IOC_MAGIC, 30);
constexpr unsigned long FP_IOC_LHBM_TEMPERATURE = _IO(FP_IOC_MAGIC, 31);
constexpr unsigned long FP_IOC_INTR3_ENABLE = _IO(FP_IOC_MAGIC, 34);
constexpr unsigned long FP_IOC_INTR3_DISABLE = _IO(FP_IOC_MAGIC, 35);

// ---------------------------------------------------------------------------
// Power state
// ---------------------------------------------------------------------------

enum class PowerState : int32_t {
    Off = 0,
    On = 1,
};

// ---------------------------------------------------------------------------
// Event transport
// ---------------------------------------------------------------------------

// Event and module values: the same driver's include/fingerprint_event.h.
enum Event : int32_t {
    E_FP_EVENT_TEST = 0,
    E_FP_EVENT_IRQ = 1,
    E_FP_EVENT_SCR_OFF = 2,
    E_FP_EVENT_SCR_ON = 3,
    E_FP_EVENT_TP_TOUCHDOWN = 4,
    E_FP_EVENT_TP_TOUCHUP = 5,
    E_FP_EVENT_UI_READY = 6,
    E_FP_EVENT_UI_DISAPPEAR = 7,
    E_FP_EVENT_STOP_INTERRUPT = 8,
    E_FP_EVENT_INVALID = 9,
    E_FP_EVENT_AIFILM_INFO = 10,
    E_FP_EVENT_MISTOUCH_UNCLASP = 11,
    E_FP_EVENT_MISTOUCH_CLASP = 12,
    E_FP_EVENT_UNDERWATER_INFO = 13,
};

enum EventModule : int32_t {
    E_FP_TP = 0,
    E_FP_LCD = 1,
    E_FP_HAL = 2,
    E_FP_SENSOR = 3,
    E_TP_AIFILM = 4,
    E_FP_TP_GRIP = 5,
};

constexpr int32_t FP_DRIVER_NETLINK = 1;
constexpr int32_t FP_DRIVER_INTERRUPT = 2;
constexpr size_t MAX_MESSAGE_SIZE = 128;

// fp_driver.h::NETLINKROUTE; consumed by fp_netlink.c::fp_netlink_init().
constexpr int NETLINKROUTE = 25;

// Payload the driver queues for every event (kernel `fingerprint_message_t`).
// Touch events carry their coordinates in outBuf.
struct FingerprintMessage {
    EventModule module;
    Event event;
    int32_t inSize;
    char inBuf[MAX_MESSAGE_SIZE];
    int32_t outSize;
    char outBuf[MAX_MESSAGE_SIZE];
};

static_assert(std::is_standard_layout_v<FingerprintMessage>);
static_assert(std::is_trivially_copyable_v<FingerprintMessage>);
static_assert(sizeof(FingerprintMessage) == 272);
static_assert(offsetof(FingerprintMessage, module) == 0);
static_assert(offsetof(FingerprintMessage, event) == 4);
static_assert(offsetof(FingerprintMessage, inSize) == 8);
static_assert(offsetof(FingerprintMessage, inBuf) == 12);
static_assert(offsetof(FingerprintMessage, outSize) == 140);
static_assert(offsetof(FingerprintMessage, outBuf) == 144);

}  // namespace driver
}  // namespace fingerprint
}  // namespace android
