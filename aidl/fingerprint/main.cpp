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
#include <string>

using aidl::android::hardware::biometrics::fingerprint::IFingerprint;
using android::fingerprint::Fingerprint;

namespace {
constexpr int32_t kRetryCount = 20;
constexpr int32_t kRetryDelayUs = 500000;
}  // namespace

int main(int /*argc*/, char** /*argv*/) {
    LOG(INFO) << "Starting Oplus fingerprint AIDL service";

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

    auto hal = ndk::SharedRefBase::make<Fingerprint>();

    bool initialized = false;
    for (int32_t attempt = kRetryCount; attempt > 0; --attempt) {
        if (hal->init() == 0) {
            initialized = true;
            break;
        }
        LOG(ERROR) << "Fingerprint initialization failed; retries remaining: " << attempt - 1;
        if (attempt > 1) usleep(kRetryDelayUs);
    }
    if (!initialized) {
        LOG(ERROR) << "Fingerprint initialization exhausted its retry budget";
        return EXIT_FAILURE;
    }
    const std::string instance = std::string(IFingerprint::descriptor) + "/default";
    binder_status_t status = AServiceManager_addService(hal->asBinder().get(), instance.c_str());
    if (status != STATUS_OK) {
        LOG(ERROR) << "Fingerprint service registration failed, descriptor="
                   << IFingerprint::descriptor << " status=" << status;
        return EXIT_FAILURE;
    }
    LOG(INFO) << "Registered " << instance;

    ABinderProcess_joinThreadPool();
    LOG(ERROR) << "Fingerprint Binder thread pool exited unexpectedly";
    return EXIT_FAILURE;
}
