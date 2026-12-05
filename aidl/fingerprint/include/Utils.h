/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <cstdint>
#include <string>

namespace android {
namespace fingerprint {

// Small stateless helpers shared by the HAL.
class Utils {
  public:
    Utils() = delete;

    // Process-local TA compatibility view; this does not change system properties.
    static std::string getTaProperty(const std::string& key, const std::string& defaultValue = "");
    static bool setProperty(const std::string& key, const std::string& value);

    static bool isFileExist(const std::string& path);

    // AIDL exposes opaque TA identifiers as signed int64 values. Preserve
    // their complete bit pattern explicitly in both signed/unsigned directions.
    static int64_t toAidlOpaqueId(uint64_t value);
    static uint64_t toTaOpaqueId(int64_t value);

    // Elapsed time including suspend, for cooldown and cached-prearm age.
    static uint64_t getBootTimeUs();
};

}  // namespace fingerprint
}  // namespace android
