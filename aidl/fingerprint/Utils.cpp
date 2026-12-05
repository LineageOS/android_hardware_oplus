/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "Utils.h"

#include <android-base/chrono_utils.h>

#include <bit>
#include <chrono>

namespace android {
namespace fingerprint {

int64_t Utils::toAidlOpaqueId(uint64_t value) {
    return std::bit_cast<int64_t>(value);
}

uint64_t Utils::toTaOpaqueId(int64_t value) {
    return std::bit_cast<uint64_t>(value);
}

uint64_t Utils::getBootTimeUs() {
    const auto elapsed = android::base::boot_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
}

}  // namespace fingerprint
}  // namespace android
