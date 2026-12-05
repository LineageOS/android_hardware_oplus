/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <bit>

static_assert(std::endian::native == std::endian::little,
              "The recovered Oplus TA wire protocol requires a little-endian target");

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace android {
namespace fingerprint {

// Little-endian field access for the TA's flat command/response buffers. The
// span overload ignores out-of-range accesses.

inline uint32_t readU32(std::span<const uint8_t> buffer, size_t offset = 0) {
    uint32_t value = 0;
    if (offset <= buffer.size() && sizeof(value) <= buffer.size() - offset) {
        std::memcpy(&value, buffer.data() + offset, sizeof(value));
    }
    return value;
}

}  // namespace fingerprint
}  // namespace android
