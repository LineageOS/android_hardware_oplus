/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>

#include <V2_1/SubHal.h>

namespace android {
namespace hardware {
namespace sensors {
namespace V2_1 {
namespace subhal {
namespace implementation {

using ::android::hardware::sensors::V2_1::implementation::ISensorsSubHal;

// Decodes an Itanium (ARM variant on arm/arm64) member function pointer. Only virtual functions
// in the primary vtable, i.e. without this-adjustment, are supported.
template <typename Pmf>
std::optional<size_t> GetVtableSlot(Pmf pmf) {
    struct {
        uintptr_t ptr;
        ptrdiff_t adj;
    } raw;
    static_assert(sizeof(raw) == sizeof(pmf));
    std::memcpy(&raw, &pmf, sizeof(raw));
#if defined(__arm__) || defined(__aarch64__)
    if ((raw.adj & 1) == 0 || (raw.adj >> 1) != 0) {
        return std::nullopt;
    }
    return raw.ptr / sizeof(void*);
#else
    if ((raw.ptr & 1) == 0 || raw.adj != 0) {
        return std::nullopt;
    }
    return (raw.ptr - 1) / sizeof(void*);
#endif
}

struct VtableHook {
    const char* name;
    std::optional<size_t> slot;
    void* replacement;
    // May be another library's hook rather than the target's method.
    void** original;
};

// Must be called from sensorsHalGetSubHal_2_1(), before HalProxy initializes any sub-HAL.
// HalProxy's own dlopen() returns the same handle, hence the same instance.
ISensorsSubHal* GetTargetSubHal(const char* lib_name);

bool InstallVtableHooks(ISensorsSubHal* target, std::span<VtableHook> hooks);

}  // namespace implementation
}  // namespace subhal
}  // namespace V2_1
}  // namespace sensors
}  // namespace hardware
}  // namespace android
