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

// Returns the vtable slot of a virtual member function pointer, decoded per the Itanium C++ ABI
// (with the ARM variant used on arm and arm64). Returns nullopt for non-virtual functions and for
// functions that need a this-adjustment, i.e. aren't reachable through the primary vtable.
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
    // Receives the entry that was replaced: the target's own method, or another library's hook
    // if the target was hooked already. Either way it must be called with the target as `this`.
    void** original;
};

// Loads a sensors sub-HAL library and returns its (singleton) sub-HAL instance. Must be called
// from sensorsHalGetSubHal_2_1(), i.e. before HalProxy initializes any sub-HAL. HalProxy's own
// dlopen() of the same library returns the same handle and hence the same instance.
ISensorsSubHal* GetTargetSubHal(const char* lib_name);

// Replaces the given entries in the primary vtable of a sub-HAL instance. Every entry is
// validated before any is patched, so the target is never left half-hooked.
bool InstallVtableHooks(ISensorsSubHal* target, std::span<VtableHook> hooks);

}  // namespace implementation
}  // namespace subhal
}  // namespace V2_1
}  // namespace sensors
}  // namespace hardware
}  // namespace android
