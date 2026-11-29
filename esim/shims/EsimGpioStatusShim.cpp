/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "OPlusEsimGpioStatusShim"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/properties.h>
#include <android-base/unique_fd.h>

#include <fcntl.h>

using android::base::GetProperty;
using android::base::ReadFullyAtOffset;
using android::base::SetProperty;
using android::base::unique_fd;

namespace {
constexpr char kGpioStatusProp[] = "persist.vendor.oplus.radio.esim.gpio.status";
constexpr char kReservePartition[] = "/dev/block/bootdevice/by-name/oplusreserve1";
constexpr off64_t kGpioStatusOffset = 0x48b000;

// The HAL switches the eSIM off when the prop is unset, so restore it on first boot.
__attribute__((constructor)) void RestoreGpioStatus() {
    if (!GetProperty(kGpioStatusProp, "").empty()) {
        return;
    }

    unique_fd fd(TEMP_FAILURE_RETRY(open(kReservePartition, O_RDONLY | O_CLOEXEC)));
    char status;
    if (!fd.ok() || !ReadFullyAtOffset(fd, &status, sizeof(status), kGpioStatusOffset)) {
        PLOG(ERROR) << "Failed to read " << kReservePartition;
        return;
    }

    if (status == '0' || status == '1') {
        SetProperty(kGpioStatusProp, std::string(1, status));
    }
}
}  // namespace
