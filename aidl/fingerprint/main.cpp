/*
 * Copyright (C) 2020 The Android Open Source Project
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "Fingerprint.h"

#include <android-base/logging.h>
#include <android-base/properties.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include <unistd.h>

#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>

using android::fingerprint::Fingerprint;

namespace {
constexpr int32_t kRetryCount = 20;
constexpr int32_t kRetryDelayUs = 500000;
}  // namespace

int main() {
    // The stock HAL publishes both of these unconditionally at startup; the
    // framework and the OPLUS tooling read them.
    for (const char* key :
         {"vendor.fingerprint.aidl.support", "persist.vendor.fingerprint.optical.support"}) {
        if (!android::base::SetProperty(key, "1")) {
            LOG(WARNING) << "[FP_HAL][Service] failed to set " << key;
        }
    }

    ABinderProcess_setThreadPoolMaxThreadCount(4);
    ABinderProcess_startThreadPool();

    std::shared_ptr<Fingerprint> hal = ndk::SharedRefBase::make<Fingerprint>();

    bool initialized = false;
    for (int32_t attempt = kRetryCount; attempt > 0; --attempt) {
        const int ret = hal->init();
        if (ret == 0) {
            initialized = true;
            break;
        }
        LOG(ERROR) << "Fingerprint initialization failed: " << ret
                   << "; retries remaining: " << attempt - 1;
        if (attempt > 1) usleep(kRetryDelayUs);
    }
    if (!initialized) {
        LOG(ERROR) << "Fingerprint initialization exhausted its retry budget";
        return EXIT_FAILURE;
    }
    const std::string instance = std::string(Fingerprint::descriptor) + "/default";
    const binder_exception_t exception =
            AServiceManager_addService(hal->asBinder().get(), instance.c_str());
    if (exception != EX_NONE) {
        LOG(ERROR) << "Fingerprint service registration failed: " << instance
                   << " exception=" << exception;
        return EXIT_FAILURE;
    }
    LOG(INFO) << "Registered " << instance;

    ABinderProcess_joinThreadPool();
    LOG(ERROR) << "Fingerprint Binder thread pool exited unexpectedly";
    return EXIT_FAILURE;  // should not reach
}
