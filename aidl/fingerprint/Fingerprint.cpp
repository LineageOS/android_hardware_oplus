/*
 * Copyright (C) 2020 The Android Open Source Project
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "Fingerprint.h"

#include "FingerprintConfig.h"
#include "FpCa.h"
#include "OplusSessionBackend.h"
#include "Session.h"

#include <aidl/android/hardware/biometrics/common/ComponentInfo.h>
#include <aidl/android/hardware/biometrics/common/SensorStrength.h>
#include <aidl/android/hardware/biometrics/fingerprint/FingerprintSensorType.h>
#include <aidl/android/hardware/biometrics/fingerprint/SensorLocation.h>
#include <android-base/properties.h>

#include <unistd.h>
#include <cerrno>
#include <cstdint>
#include <utility>

using aidl::android::hardware::biometrics::common::ComponentInfo;
using aidl::android::hardware::biometrics::common::SensorStrength;
using aidl::android::hardware::biometrics::fingerprint::FingerprintSensorType;
using aidl::android::hardware::biometrics::fingerprint::SensorLocation;

namespace android {
namespace fingerprint {

namespace {
constexpr char kSensorIdProperty[] = "persist.vendor.fingerprint.virtual.sensor_id";
constexpr int32_t kDefaultSensorId = 1;

int32_t configuredSensorId() {
    const int32_t value = ::android::base::GetIntProperty(kSensorIdProperty, kDefaultSensorId);
    return value >= 0 ? value : kDefaultSensorId;
}
}  // namespace

Fingerprint::Fingerprint()
    : mContext(std::make_unique<OplusHardwareContext>()), mSensorId(configuredSensorId()) {}

Fingerprint::~Fingerprint() {
    if (mSession != nullptr) {
        mSession->close();
        mSession.reset();
    }
    if (mContext != nullptr) {
        mContext->deinit();
    }
}

int Fingerprint::init() {
    if (mInitialized) {
        return 0;
    }
    if (mContext->init() != 0) {
        return -1;
    }
    mInitialized = true;
    return 0;
}

void Fingerprint::fillComponentInfo(SensorProps* props) {
    FingerprintConfig* config = mContext->config();

    ComponentInfo fingerprint = {};
    fingerprint.componentId = "fingerprint";
    fingerprint.hardwareVersion = ::android::base::GetProperty("ro.boot.prjname", "unknown");
    // The project and HAL revision are known; no trusted sensor firmware/serial
    // or algorithm revision was recovered. Leave those fields unspecified.
    fingerprint.firmwareVersion = "";
    fingerprint.serialNumber = "";
    fingerprint.softwareVersion = config != nullptr ? config->version() : "";

    ComponentInfo algorithm = {};
    algorithm.componentId = "Algorithm matching";
    algorithm.hardwareVersion = "";
    algorithm.firmwareVersion = "";
    algorithm.serialNumber = "";
    algorithm.softwareVersion = "";

    props->commonProps.componentInfo = {fingerprint, algorithm};
}

ndk::ScopedAStatus Fingerprint::getSensorProps(std::vector<SensorProps>* out) {
    if (out == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    FingerprintConfig* config = mContext->config();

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
    fillComponentInfo(&props);

    props.sensorType =
            config != nullptr ? config->sensorTypeEnum() : FingerprintSensorType::UNKNOWN;

    SensorLocation location = {};
    const auto geometry =
            config != nullptr ? config->sensorGeometry() : FingerprintConfig::SensorGeometry{};
    location.sensorLocationX = geometry.x;
    location.sensorLocationY = geometry.y;
    location.sensorRadius = geometry.radius;
    props.sensorLocations = {location};

    props.supportsNavigationGestures = false;
    props.supportsDetectInteraction = true;

    // The HAL reads the display touches from the driver itself; illumination is
    // the framework's — its UDFPS dim layer is what the display stack turns
    // into panel HBM — so it must be told the HAL does not control it.
    const bool udfps = props.sensorType == FingerprintSensorType::UNDER_DISPLAY_OPTICAL ||
                       props.sensorType == FingerprintSensorType::UNDER_DISPLAY_ULTRASONIC;
    props.halHandlesDisplayTouches = udfps;
    props.halControlsIllumination = false;

    *out = {std::move(props)};
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Fingerprint::createSession(int32_t sensorId, int32_t userId,
                                              const std::shared_ptr<ISessionCallback>& callback,
                                              std::shared_ptr<ISession>* out) {
    if (out == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    if (sensorId < 0 || userId < 0 || callback == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    if (sensorId != mSensorId) {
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
        (void)backend->close();
        return ndk::ScopedAStatus::fromStatus(deathStatus);
    }
    if (!backend->activate([weakSession](SessionEvent event) {
            if (const auto session = weakSession.lock()) {
                session->postEvent(std::move(event));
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
        report += std::string("profile=") +
                  (config->isLegacyUffTa() ? "legacy-jv" : "nonlegacy-assumed") +
                  " settle_ms=" + std::to_string(config->captureSettleDelayMs()) +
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
