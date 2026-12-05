/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "FpCa.h"
#include "TaProtocol.h"

#include <android-base/logging.h>
#include <android-base/properties.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <ctime>
#include <optional>
#include <string>
#include <string_view>

namespace android {
namespace fingerprint {

bool taLogRequested() {
    // Global verbosity must never enable raw TA diagnostics by itself.
    const auto level = android::base::GetProperty("log.tag.OplusFingerprintTa", "");
    return level == "V" || level == "VERBOSE";
}

std::string_view taNameToString(TaName name) {
    switch (name) {
        case TaName::UffSpi:
            return "uff_spi";
        case TaName::UffGx:
            return "uff_gx";
        case TaName::UffJv:
            return "uff_jv";
        default:
            return {};
    }
}

bool firmwareInstalled(TaName name, int mode) {
    const auto image = taNameToString(name);
    if (image.empty()) return false;
    for (const char* path : kTaFirmwarePaths) {
        std::string file(path);
        file.append("/").append(image).append(".mdt");
        if (access(file.c_str(), mode) == 0) return true;
    }
    return false;
}

namespace {
std::optional<TaName> resolveDiscoveredImage(int32_t index) {
    // Optical images only. Index 13 is GX in the older table and was
    // reassigned to the unsupported ultrasonic backend in the newer one.
    switch (index) {
        case 1:
        case 7:
        case 13:
        case 14:
        case 16:
            return TaName::UffGx;
        case 2:
        case 3:
        case 10:
        case 11:
        case 12:
        case 15:
            return TaName::UffJv;
        default:
            return std::nullopt;
    }
}
}  // namespace

int FpCa::discover(const std::function<int()>& reset, TaIdentity* identity) {
    if (identity == nullptr || !reset || mStarted) return -EINVAL;
    const int start = startTa(TaName::UffSpi);
    if (start != 0) return start;

    auto request = ta::DiscoveryCommand{};
    request.header.command = static_cast<TaCmd>(UINT32_MAX);
    int result = sendCommand(ta::bytes(request));
    const auto candidates = request.reply;
    if (result == 0 && (candidates.count <= 0 ||
                        static_cast<size_t>(candidates.count) > candidates.imageIndices.size())) {
        LOG(ERROR) << "uff_spi: invalid candidate count " << candidates.count;
        result = -EPROTO;
    }

    std::optional<TaIdentity> selected;
    if (result == 0) {
        for (int32_t i = 0; i < candidates.count; ++i) {
            const auto index = candidates.imageIndices[i];
            const auto image = resolveDiscoveredImage(index);
            LOG(DEBUG) << "uff_spi: candidate " << (i + 1) << "/" << candidates.count
                       << " index=" << index
                       << " image=" << (image ? taNameToString(*image) : "unsupported");
            if (!image) continue;
            if (!firmwareInstalled(*image, R_OK)) {
                LOG(WARNING) << "uff_spi: cannot read " << taNameToString(*image) << ".mdt";
                continue;
            }
            const auto& sensor = candidates.sensorIds[i];
            if (sensor[0] == '\0') {
                LOG(WARNING) << "uff_spi: empty sensor ID for index=" << index;
                result = -EPROTO;
                continue;
            }
            // A single candidate is already selected by the listing command.
            // Multiple candidates require the sensor reset/probe used by stock.
            if (candidates.count > 1) {
                result = reset();
                if (result != 0) break;
                request = {};
                request.header.command = static_cast<TaCmd>(index);
                result = sendCommand(ta::bytes(request));
                if (result != 0) {
                    LOG(WARNING) << "uff_spi: probe failed for index=" << index << ": " << result;
                    continue;
                }
            }
            // This is a fixed-width field in both packets, not a C string.
            // Preserve all 32 bytes; do not over-read a full-width identifier.
            selected = TaIdentity{.image = *image, .sensorId = sensor};
            break;
        }
    }

    // A shutdown error blocks identity publication. Cleanup may still own a handle.
    const int shutdown = closeTa();
    if (shutdown != 0) return shutdown;
    if (!selected) return result != 0 ? result : -ENODEV;
    *identity = *selected;
    return 0;
}

int FpCa::startTa(TaName name) {
    if (mStarted) return -EBUSY;
    const int ret = doStartTa(name);
    mStarted = (ret == 0);
    if (ret != 0) {
        // A failed QSEE start may still return an owned partial handle.
        const int cleanupRet = doCloseTa();
        if (cleanupRet != 0) {
            mStarted = true;
            LOG(ERROR) << "FpCa: cleanup after failed TA start failed: " << cleanupRet;
        }
    }
    return ret;
}

int FpCa::closeTa() {
    if (!mStarted) {
        return 0;
    }
    const int ret = doCloseTa();
    if (ret == 0) {
        mStarted = false;
    }
    return ret;
}

int FpCa::sendCommand(std::span<uint8_t> buffer) {
    if (buffer.size() < sizeof(ta::Header) || buffer.size() > kMaxTaCommandSize) {
        return -EINVAL;
    }
    if (!mStarted) {
        LOG(ERROR) << "FpCa: TA not loaded";
        return kTaNotLoaded;
    }

    // Fill the header fields owned by the transport layer.
    struct timeval tv = {};
    gettimeofday(&tv, nullptr);
    struct tm tm = {};
    localtime_r(&tv.tv_sec, &tm);
    // All callers supply one of the declared command packets (at least a Header).
    ta::Header header = {};
    memcpy(&header, buffer.data(), sizeof(header));
    header.timestampMs = ta::millisecondsSinceLocalMidnight(tm, tv.tv_usec);
    header.commandLength = static_cast<uint32_t>(buffer.size());
    header.extraLength = mExtraLength;
    memcpy(buffer.data(), &header, sizeof(header));

    return doSendCommand(buffer);
}

}  // namespace fingerprint
}  // namespace android
