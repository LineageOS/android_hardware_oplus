/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "FpCa.h"
#include "TaProtocol.h"

#include <android-base/logging.h>
#include <sys/time.h>

#include <cerrno>
#include <cstring>
#include <ctime>

namespace android {
namespace fingerprint {

std::string_view taNameToString(TaName name) {
    // This initial backend supports the qualified UFF JV trustlet only. The enum
    // retains upstream image-table values for ABI/documentation compatibility.
    return name == TaName::UffJv ? std::string_view("uff_jv") : std::string_view{};
}

FpCa::FpCa(std::string_view name) : mName(name) {}

int FpCa::startTa(TaName name) {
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
