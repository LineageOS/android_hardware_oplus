/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "SubHalHook.h"

#include <dlfcn.h>
#include <sys/mman.h>
#include <unistd.h>

#include <vector>

#include <android-base/logging.h>

namespace android {
namespace hardware {
namespace sensors {
namespace V2_1 {
namespace subhal {
namespace implementation {
namespace {

void** GetVtableEntry(void* object, size_t slot) {
    return *reinterpret_cast<void***>(object) + slot;
}

bool WriteVtableEntry(void** entry, void* value) {
    const auto page_size = static_cast<uintptr_t>(sysconf(_SC_PAGESIZE));
    const auto addr = reinterpret_cast<uintptr_t>(entry);
    const auto page = reinterpret_cast<void*>(addr & ~(page_size - 1));

    if (mprotect(page, page_size, PROT_READ | PROT_WRITE) != 0) {
        PLOG(ERROR) << "mprotect(RW) failed for vtable entry " << entry;
        return false;
    }
    __atomic_store_n(entry, value, __ATOMIC_RELEASE);
    if (mprotect(page, page_size, PROT_READ) != 0) {
        PLOG(WARNING) << "mprotect(R) failed for vtable entry " << entry;
    }
    return true;
}

}  // anonymous namespace

ISensorsSubHal* GetTargetSubHal(const char* lib_name) {
    void* handle = dlopen(lib_name, RTLD_NOW);
    if (handle == nullptr) {
        LOG(ERROR) << "dlopen " << lib_name << " failed: " << dlerror();
        return nullptr;
    }

    const auto get_sub_hal = reinterpret_cast<ISensorsSubHal* (*)(uint32_t*)>(
            dlsym(handle, "sensorsHalGetSubHal_2_1"));
    if (get_sub_hal == nullptr) {
        LOG(ERROR) << "sensorsHalGetSubHal_2_1 is missing from " << lib_name;
        return nullptr;
    }

    uint32_t version = 0;
    auto* target = get_sub_hal(&version);
    if (target == nullptr || version != SUB_HAL_2_1_VERSION) {
        LOG(ERROR) << lib_name << " returned sub-HAL " << target << " version " << std::hex
                   << version;
        return nullptr;
    }
    return target;
}

bool InstallVtableHooks(ISensorsSubHal* target, std::span<VtableHook> hooks) {
    std::vector<void**> entries;
    entries.reserve(hooks.size());

    for (const auto& hook : hooks) {
        if (!hook.slot) {
            LOG(ERROR) << "Unable to determine vtable slot of " << hook.name;
            return false;
        }
        void** entry = GetVtableEntry(target, *hook.slot);

        // The entry is either the target's method or another library's hook, both of which
        // must be code in a loaded object.
        Dl_info info;
        if (dladdr(*entry, &info) == 0 || info.dli_fbase == nullptr) {
            LOG(ERROR) << "vtable slot " << *hook.slot << " (" << hook.name
                       << ") doesn't point into a loaded object";
            return false;
        }
        entries.push_back(entry);
    }

    for (size_t i = 0; i < hooks.size(); i++) {
        *hooks[i].original = *entries[i];
        if (!WriteVtableEntry(entries[i], hooks[i].replacement)) {
            LOG(FATAL) << "Failed to hook " << hooks[i].name;
        }
        Dl_info info;
        const bool resolved = dladdr(*hooks[i].original, &info) != 0 && info.dli_fname != nullptr;
        LOG(INFO) << "Hooked " << hooks[i].name << " (slot " << *hooks[i].slot << ", previously in "
                  << (resolved ? info.dli_fname : "?") << ")";
    }
    return true;
}

}  // namespace implementation
}  // namespace subhal
}  // namespace V2_1
}  // namespace sensors
}  // namespace hardware
}  // namespace android
