/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "FingerprintConfig.h"

#include "ByteBuffer.h"
#include "FpCa.h"
#include "TaProtocol.h"
#include "Utils.h"

#include <aidl/android/hardware/biometrics/fingerprint/FingerprintSensorType.h>

#include <android-base/logging.h>
#include <android-base/properties.h>
#include <android-base/strings.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <fstream>
#include <limits>
#include <optional>
#include <utility>

namespace android {
namespace fingerprint {

namespace {
constexpr char kLcdInfoPath[] = "/proc/devinfo/lcd";
constexpr char kHalVersion[] = "UFF V1.0.0.0";
constexpr size_t kLcdInfoReadSize = 128;
// Supported service budget, not a claim about a TA's physical validity range.
// Reject longer profiles rather than guessing an optically equivalent delay;
// leave the rest of the 30-second touch budget for readiness and secure work.
constexpr uint32_t kMaxSupportedSettleDelayMs = 1000;

constexpr char kSensorTypeProperty[] = "persist.vendor.fingerprint.sensor_type";
constexpr char kSensorLocationProperty[] = "persist.vendor.fingerprint.optical.sensorlocation";
constexpr char kIconSizeProperty[] = "persist.vendor.fingerprint.optical.iconsize";

std::optional<int32_t> parseNonnegative(const std::string& value) {
    int32_t number = 0;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), number);
    if (error != std::errc{} || end != value.data() + value.size() || number < 0) {
        return std::nullopt;
    }
    return number;
}

// The TA separates the pair with a double colon ("720::2353"); Tokenize skips
// the empty field, so Y is the second token.
std::optional<std::pair<int32_t, int32_t>> parseSensorLocation(const std::string& value) {
    const auto parts = android::base::Tokenize(value, ":");
    if (parts.size() != 2) {
        return std::nullopt;
    }
    const auto x = parseNonnegative(parts[0]);
    const auto y = parseNonnegative(parts[1]);
    if (!x || !y) return std::nullopt;
    return std::make_pair(*x, *y);
}

// The icon is a circle whose diameter the TA reports.
int32_t iconSizeToRadius(const std::string& value) {
    const auto diameter = parseNonnegative(value);
    return diameter && *diameter >= 2 ? *diameter / 2 : 0;
}

std::optional<std::pair<int32_t, int32_t>> readDisplaySize() {
    // DRM reports the panel's native modes. These are bounds from the running
    // device, not dimensions borrowed from another product. Older drivers may
    // expose neither connector; in that case only representable-circle bounds
    // can be checked here and display qualification remains a target check.
    for (const char* path :
         {"/sys/class/drm/card0-DSI-1/modes", "/sys/class/drm/card0-DSI-2/modes"}) {
        std::ifstream file(path);
        std::string mode;
        if (!(file >> mode)) continue;
        const auto separator = mode.find('x');
        if (separator == std::string::npos) continue;
        const auto width = parseNonnegative(mode.substr(0, separator));
        const auto height = parseNonnegative(mode.substr(separator + 1));
        if (width && height && *width > 0 && *height > 0) return std::make_pair(*width, *height);
    }
    return std::nullopt;
}

std::optional<FingerprintConfig::SensorGeometry> parseGeometry(const std::string& location,
                                                               const std::string& diameter) {
    const auto center = parseSensorLocation(location);
    const int32_t radius = iconSizeToRadius(diameter);
    if (!center || radius <= 0) return std::nullopt;
    const auto [x, y] = *center;
    const int32_t limit = std::numeric_limits<int32_t>::max() - radius;
    if (x < radius || y < radius || x > limit || y > limit) return std::nullopt;
    if (const auto display = readDisplaySize();
        display && (x + radius > display->first || y + radius > display->second)) {
        return std::nullopt;
    }
    return FingerprintConfig::SensorGeometry{x, y, radius};
}

template <size_t N>
void writeField(std::array<char, N>& field, const std::string& value) {
    memcpy(field.data(), value.data(), std::min(value.size(), field.size()));
}

std::string fieldString(const ta::ConfigFieldCommand& response,
                        size_t maxLength = ta::kConfigStringSize) {
    const char* text = reinterpret_cast<const char*>(response.value.data());
    return std::string(text, strnlen(text, maxLength));
}

void publishProperty(const char* key, const std::string& value) {
    if (!value.empty() && !Utils::setProperty(key, value)) {
        LOG(WARNING) << "FingerprintConfig: failed to set " << key;
    }
}

/*
 * Canonical LCD category selected from /proc/devinfo/lcd, as in stock V1.
 * The TA receives this category rather than arbitrary model/suffix text.
 */
std::string readLcdType() {
    std::ifstream in(kLcdInfoPath, std::ios::binary);
    if (!in.is_open()) {
        return "SDC";
    }
    char raw[kLcdInfoReadSize] = {};
    in.read(raw, sizeof(raw));
    std::string info(raw, static_cast<size_t>(in.gcount()));
    std::transform(info.begin(), info.end(), info.begin(),
                   [](unsigned char c) { return std::toupper(c); });

    if (info.find("BOE") != std::string::npos || info.find("P_3") != std::string::npos) {
        return "BOE";
    }
    if (info.find("SAMSUNG") != std::string::npos) {
        if (info.find("S6E3HC4") != std::string::npos) return "SDC_1";
        if (info.find("AMB670YF") != std::string::npos) return "SDC_2";
        return "SDC";
    }
    // Stock canonical categories, in its original precedence order. The TA
    // expects the category, not a suffix copied from the devinfo text.
    static constexpr struct {
        const char* keyword;
        const char* category;
    } kPanels[] = {
            {"P_1", "SDC"},           {"TM", "TM"},        {"TIANMA", "TM"},    {"P_7", "TM"},
            {"VISIONOX", "VISIONOX"}, {"P_B", "VISIONOX"}, {"VXN", "VISIONOX"},
    };
    for (const auto& panel : kPanels) {
        if (info.find(panel.keyword) != std::string::npos) return panel.category;
    }
    return "SDC";
}

// The TA keys its per-project data off this. ro.separate.soft is authoritative;
// ro.boot.prjname is only a fallback for when it is absent or a placeholder.
std::string readProjectName() {
    std::string project = Utils::getTaProperty("ro.separate.soft", "");
    if (project.empty() || project.front() == '0') {
        project = Utils::getTaProperty("ro.boot.prjname", project);
    }
    return project;
}
}  // namespace

int FingerprintConfig::init() {
    mSensorType = Utils::getTaProperty(kSensorTypeProperty, "");

    const auto location = Utils::getTaProperty(kSensorLocationProperty, "");
    const auto diameter = Utils::getTaProperty(kIconSizeProperty, "");
    if (const auto geometry = parseGeometry(location, diameter)) {
        mGeometry = *geometry;
    } else if (!location.empty() || !diameter.empty()) {
        LOG(WARNING) << "FingerprintConfig: ignoring incomplete or invalid persistent geometry";
    }

    // The vendor publishes the HAL version for the rest of the stack to read;
    // nothing else writes this property.
    mVersion = kHalVersion;
    if (!Utils::setProperty("persist.vendor.fingerprint.version", mVersion)) {
        LOG(WARNING) << "FingerprintConfig: failed to set "
                        "persist.vendor.fingerprint.version";
    }

    return 0;
}

FingerprintConfig::SensorType FingerprintConfig::sensorTypeEnum() const {
    if (mSensorType == "optical") {
        return SensorType::UNDER_DISPLAY_OPTICAL;
    }
    return SensorType::UNKNOWN;
}

int FingerprintConfig::taConfigInit(FpCa* ca, TaName taName) {
    if (ca == nullptr) {
        return -1;
    }

    auto base = ta::command<ta::BaseConfigCommand>();

    const std::string project = readProjectName();
    // Resolve one complete profile before publishing SensorProps. A matching
    // firmware file is not enough to prove that its command/result protocol is
    // compatible with this optical implementation.
    const bool qualifiedProject =
            project == "22624" || project == "22625" || project == "226B2" || project == "226B3";
    if (!qualifiedProject || taName != TaName::UffJv) {
        LOG(ERROR) << "FingerprintConfig: unsupported optical profile project=" << project
                   << " ta=" << taNameToString(taName);
        return -ENOTSUP;
    }
    mLegacyUffTa = true;
    mSupportsTouchUpStatus = false;
    writeField(base.project, project);
    writeField(base.lcd, readLcdType());
    writeField(base.lockState, Utils::getTaProperty("ro.boot.vbmeta.device_state", ""));

    const int ret = ca->sendCommand(ta::bytes(base));
    if (ret != 0) {
        LOG(ERROR) << "FingerprintConfig: base config failed: " << ret;
        return ret;
    }

    auto query = [ca](TaConfigField selector, uint32_t length, ta::ConfigFieldCommand* out) -> int {
        auto command = ta::command<ta::ConfigFieldCommand>();
        command.selector = selector;
        command.requestedLength = length;
        const int result = ca->sendCommand(ta::bytes(command));
        *out = command;
        return result;
    };

    // These lengths are the TA's own field sizes; asking for more is rejected
    // with a non-zero status.
    ta::ConfigFieldCommand response = {};
    if (query(TaConfigField::TaLogBufLen, sizeof(uint32_t), &response) == 0) {
        const uint32_t logLength = readU32(response.value.data());
        const bool keepTaLog =
                android::base::GetBoolProperty("persist.vendor.fingerprint.talog", false);
        // The log area is not consumed unless talog tracing is enabled. Send
        // no trailing buffer on the normal path.
        const uint32_t usedLength = keepTaLog && logLength <= kMaxTaLogSize ? logLength : 0;
        if (keepTaLog && logLength > kMaxTaLogSize) {
            LOG(WARNING) << "FingerprintConfig: rejecting oversized TA log area";
        }
        LOG(INFO) << "FingerprintConfig: TA log buffer " << logLength << " bytes, using "
                  << usedLength;
        ca->setExtraLength(usedLength);
    } else {
        LOG(WARNING) << "FingerprintConfig: TA log buffer query failed";
    }
    const int hmacRet = query(TaConfigField::HmacKeyDelay, sizeof(uint32_t), &response);
    if (hmacRet != 0) {
        LOG(ERROR) << "FingerprintConfig: HMAC delay query failed: " << hmacRet;
        return hmacRet;
    }
    mHmacKeyDelay = readU32(response.value.data());
    if (query(TaConfigField::CaptureSettleDelayMs, sizeof(uint32_t), &response) == 0) {
        const uint32_t delay = readU32(response.value.data());
        if (delay > kMaxSupportedSettleDelayMs) {
            LOG(ERROR) << "FingerprintConfig: settling interval " << delay
                       << " ms exceeds this service's supported 1000 ms budget";
            return -ERANGE;
        }
        if (delay != 0) mCaptureSettleDelayMs = delay;
    }
    if (query(TaConfigField::ResetGpioLowWhenIdle, sizeof(uint32_t), &response) == 0) {
        mResetGpioPolicy = readU32(response.value.data()) != 0 ? ResetGpioPolicy::RaiseAndRelease
                                                               : ResetGpioPolicy::RaiseOnly;
    }
    // Stock queries this in V1, V2 and V3. A missing optional selector keeps
    // the ordinary study command; it must not prevent the sensor from starting.
    mStudySplitEnabled = false;
    if (query(TaConfigField::StudySplitEnable, sizeof(uint32_t), &response) == 0) {
        mStudySplitEnabled = readU32(response.value.data()) != 0;
    } else {
        LOG(WARNING) << "FingerprintConfig: split-study query failed; using ordinary study";
    }
    if (query(TaConfigField::BrightnessStrategy, ta::kConfigStringSize, &response) == 0) {
        publishProperty("persist.vendor.fingerprint.brightness.strategy", fieldString(response));
    }

    // An unanswered string field reads as empty, which is never published.
    auto queryString = [&query](TaConfigField selector) -> std::string {
        ta::ConfigFieldCommand field = {};
        return query(selector, ta::kConfigStringSize, &field) == 0 ? fieldString(field)
                                                                   : std::string();
    };

    // The TA also carries the sensor identity and geometry. Publish it the way
    // the vendor's FingerprintConfig::setIconType() does, and apply the same
    // mapping the LineageOS SensorProps shim used, so the reported geometry is
    // correct even when the persist partition holds no stock values.
    const std::string sensorType = queryString(TaConfigField::SensorType);
    if (!sensorType.empty()) {
        mSensorType = sensorType;
    }
    publishProperty(kSensorTypeProperty, sensorType);
    publishProperty("persist.vendor.fingerprint.fp_id", queryString(TaConfigField::FpId));

    if (mSensorType == "optical" || mSensorType == "ultrasonic") {
        const std::string iconSize = queryString(TaConfigField::IconSize);
        const std::string iconLocation = queryString(TaConfigField::IconLocation);
        const std::string iconNumber = queryString(TaConfigField::IconNumber);
        const std::string sensorLocation = queryString(TaConfigField::SensorLocation);
        const std::string sensorRotation = queryString(TaConfigField::SensorRotation);
        const std::string circleNumber = queryString(TaConfigField::CircleNumber);

        // Adopt a complete TA tuple before publishing. Property-service failure
        // cannot leave this process reading an old location with a new radius.
        // If the TA has no usable tuple, keep a complete persistent fallback.
        if (const auto geometry = parseGeometry(sensorLocation, iconSize)) {
            mGeometry = *geometry;
            publishProperty(kIconSizeProperty, iconSize);
            publishProperty(kSensorLocationProperty, sensorLocation);
        } else {
            LOG(WARNING) << "FingerprintConfig: TA geometry unavailable or invalid; "
                            "using the validated persistent tuple if present";
        }
        publishProperty("persist.vendor.fingerprint.optical.iconlocation", iconLocation);
        publishProperty("persist.vendor.fingerprint.optical.iconnumber", iconNumber);
        publishProperty("persist.vendor.fingerprint.optical.sensorrotation", sensorRotation);
        publishProperty("persist.vendor.fingerprint.optical.circlenumber", circleNumber);
    }
    if (mSensorType != "optical" || mGeometry.radius <= 0) {
        LOG(ERROR) << "FingerprintConfig: unsupported sensor type or invalid "
                      "optical geometry";
        return -1;
    }
    return 0;
}

}  // namespace fingerprint
}  // namespace android
