/*
 * Copyright (C) 2020 The Android Open Source Project
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "Fingerprint.h"

#include "FingerprintConfig.h"
#include "FpCa.h"
#include "OplusHardwareContext.h"
#include "OplusSessionBackend.h"
#include "Session.h"

#include <aidl/android/hardware/biometrics/common/ComponentInfo.h>
#include <aidl/android/hardware/biometrics/common/SensorStrength.h>
#include <aidl/android/hardware/biometrics/fingerprint/FingerprintSensorType.h>
#include <android-base/properties.h>

#include <unistd.h>
#include <cerrno>
#include <cstdint>
#include <utility>

using aidl::android::hardware::biometrics::common::ComponentInfo;
using aidl::android::hardware::biometrics::common::SensorStrength;
using aidl::android::hardware::biometrics::fingerprint::FingerprintSensorType;

namespace android {
namespace fingerprint {

namespace {
constexpr char kSensorIdProperty[] = "persist.vendor.fingerprint.virtual.sensor_id";
}  // namespace

Fingerprint::Fingerprint()
    : mContext(std::make_unique<OplusHardwareContext>()),
      mSensorId(::android::base::GetIntProperty<int32_t>(kSensorIdProperty, 1, 0)) {}

Fingerprint::~Fingerprint() {
    if (mSession != nullptr) {
        mSession->close();
        mSession.reset();
    }
    mContext->deinit();
}

int Fingerprint::init() {
    return mContext->init();
}

ndk::ScopedAStatus Fingerprint::getSensorProps(std::vector<SensorProps>* out) {
    if (out == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    // Registration follows successful optical type and geometry validation.
    const auto& config = *mContext->config();

    SensorProps props = {};
    // The logical ID is snapshotted when the service is constructed. A single
    // physical sensor must not advertise one ID and later create a session that
    // uses a different per-sensor lockout namespace.
    props.commonProps.sensorId = mSensorId;
    // Stock Oplus V1/V2/V3 services advertise STRONG while their recovered
    // implementations do not perform every modern AIDL STRONG requirement
    // (notably reset-lockout HAT verification and independent ID rotation).
    // Keep that value for drop-in compatibility; it is not a claim that those
    // trusted operations are implemented by this service.
    props.commonProps.sensorStrength = SensorStrength::STRONG;
    props.commonProps.maxEnrollmentsPerUser = 5;
    ComponentInfo fingerprint = {};
    fingerprint.componentId = "fingerprint";
    fingerprint.hardwareVersion = ::android::base::GetProperty("ro.boot.prjname", "unknown");
    // The project and HAL revision are known; no trusted sensor firmware/serial
    // or algorithm revision was recovered. Leave those fields unspecified.
    fingerprint.softwareVersion = FingerprintConfig::kHalVersion;
    ComponentInfo algorithm = {};
    algorithm.componentId = "Algorithm matching";
    props.commonProps.componentInfo = {std::move(fingerprint), std::move(algorithm)};

    props.sensorType = FingerprintSensorType::UNDER_DISPLAY_OPTICAL;
    props.sensorLocations = config.sensorLocations();
    props.supportsDetectInteraction = true;

    // Native input supplies touches; the framework dim layer triggers panel HBM.
    props.halHandlesDisplayTouches = true;
    props.halControlsIllumination = false;

    *out = {std::move(props)};
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Fingerprint::createSession(int32_t sensorId, int32_t userId,
                                              const std::shared_ptr<ISessionCallback>& callback,
                                              std::shared_ptr<ISession>* out) {
    if (!out || !callback || sensorId != mSensorId || userId < 0) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    std::lock_guard lock(mSessionMutex);
    if (mSession != nullptr && !mSession->isClosed()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    auto backend = std::make_shared<OplusSessionBackend>(mContext.get(), sensorId, userId);
    if (backend->init() != 0) {
        return ndk::ScopedAStatus::fromStatus(STATUS_FAILED_TRANSACTION);
    }
    auto session = ndk::SharedRefBase::make<Session>(backend, callback);
    std::weak_ptr<Session> weakSession = session;
    const binder_status_t deathStatus = session->linkToDeath(callback->asBinder().get());
    if (deathStatus != STATUS_OK) {
        (void)session->close();
        return ndk::ScopedAStatus::fromStatus(deathStatus);
    }
    if (!backend->activate([weakSession](auto invoke, bool closing) {
            if (const auto session = weakSession.lock()) {
                session->postCallback(std::move(invoke), closing);
            }
        })) {
        (void)session->close();
        return ndk::ScopedAStatus::fromStatus(STATUS_DEAD_OBJECT);
    }
    mSession = session;
    *out = session;
    return ndk::ScopedAStatus::ok();
}

binder_status_t Fingerprint::dump(int fd, const char** args, uint32_t numArgs) {
    (void)args;
    (void)numArgs;
    if (fd < 0) {
        return STATUS_BAD_VALUE;
    }
    FingerprintConfig* config = mContext->config();
    std::string report;
    report += "OPLUS UFF fingerprint HAL\n";
    report += "sensor_id=" + std::to_string(mSensorId) + "\n";
    report += "sensor type: " + (config != nullptr ? config->sensorType() : std::string()) + "\n";
    report += "ca backend: " + mContext->ca()->name() + "\n";
    report += "ta: " + std::string(taNameToString(mContext->selectedTa())) + "\n";
    if (config != nullptr) {
        const auto policy = config->resetGpioPolicy();
        const char* resetPolicy = policy == FingerprintConfig::ResetGpioPolicy::RaiseOnly
                                          ? "raise-only"
                                          : "raise-and-release";
        report += std::string("settle_ms=") + std::to_string(config->captureSettleDelayMs()) +
                  " reset_policy=" + resetPolicy + "\n";
    }
    // Per-domain try-lock snapshots do not wait behind a stalled worker/TA.
    // No user IDs, template IDs/paths, tokens, addresses or keys are exposed.
    report += mContext->describeState();
    size_t written = 0;
    while (written < report.size()) {
        const ssize_t count = ::write(fd, report.data() + written, report.size() - written);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return count == 0 ? STATUS_FAILED_TRANSACTION : -errno;
        written += static_cast<size_t>(count);
    }
    return STATUS_OK;
}

}  // namespace fingerprint
}  // namespace android
