/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "Utils.h"

#include <android-base/properties.h>

#include <unistd.h>
#include <bit>
#include <ctime>
#include <string_view>
#include <utility>

namespace android {
namespace fingerprint {

namespace {
/*
 * Retained values from the earlier BiometricsFingerprintShim compatibility
 * recipe. A patched dependency alone does not prove runtime interposition or
 * that every TA requires this view. Keep the working local convention explicit;
 * these are not writes to Android's actual boot state.
 */
constexpr std::pair<std::string_view, std::string_view> kForcedProperties[] = {
        {"ro.boot.vbmeta.device_state", "unlocked"},
        {"ro.boot.verifiedbootstate", "orange"},
};
}  // namespace

std::string Utils::getTaProperty(const std::string& key, const std::string& defaultValue) {
    for (const auto& [name, value] : kForcedProperties) {
        if (key == name) {
            return std::string(value);
        }
    }
    return ::android::base::GetProperty(key, defaultValue);
}

bool Utils::setProperty(const std::string& key, const std::string& value) {
    return ::android::base::SetProperty(key, value);
}

bool Utils::isFileExist(const std::string& path) {
    return ::access(path.c_str(), F_OK) == 0;
}

int64_t Utils::toAidlOpaqueId(uint64_t value) {
    static_assert(sizeof(uint64_t) == sizeof(int64_t));
    return std::bit_cast<int64_t>(value);
}

uint64_t Utils::toTaOpaqueId(int64_t value) {
    static_assert(sizeof(uint64_t) == sizeof(int64_t));
    return std::bit_cast<uint64_t>(value);
}

uint64_t Utils::getBootTimeUs() {
    struct timespec ts{};
    ::clock_gettime(CLOCK_BOOTTIME, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000ULL +
           static_cast<uint64_t>(ts.tv_nsec) / 1000ULL;
}

}  // namespace fingerprint
}  // namespace android
