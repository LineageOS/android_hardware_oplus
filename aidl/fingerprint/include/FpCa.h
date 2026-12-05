/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "FpTypes.h"

#include <array>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>

namespace android {
namespace fingerprint {

// Capabilities selected by the immutable build-time UFF table profile.
// Integrations must set this from their firmware provenance, not infer it.
struct DiscoveryPolicy {
    bool legacyGxAliases = false;
    bool requestedTouchUp = false;
};

// Resolved operating image, not an index into a particular vendor HAL's table.
// Discovery also supplies the sensor identifier consumed by base configuration.
struct TaIdentity {
    TaName image = TaName::UffJv;
    std::array<char, 32> sensorId = {};
    bool requestedTouchUp = false;
};

inline constexpr uint32_t kMaxTaLogSize = 1024 * 1024;
inline constexpr uint32_t kMaxTaCommandSize = 2 * 1024 * 1024;

// Firmware search paths, tried in order. Recovered from the vendor service.
constexpr const char* kTaFirmwarePaths[] = {
        "/odm/vendor/firmware",
        "/odm/firmware",
        "/vendor/firmware",
};

bool firmwareInstalled(TaName name, int mode);

// Client application (CA) that owns a trusted-application session and
// transports fingerprint commands to it.
class FpCa {
  public:
    explicit FpCa(std::string_view name);
    virtual ~FpCa() = default;

    // Loads the TA identified by `name`. Returns 0 on success.
    int startTa(TaName name);

    // Tears the TA session down.
    int closeTa();

    // Probes through uff_spi, then closes it before returning the operating
    // identity. reset separates candidate probes without starting an algorithm
    // TA. The existing direct-JV path does not need this discovery transaction.
    int discover(const std::function<int()>& reset, TaIdentity* identity,
                 const DiscoveryPolicy& policy = {});

    // Frames and sends a command buffer. On success the response is written
    // back into `buffer` and 0 is returned; otherwise a negative/status code.
    int sendCommand(std::span<uint8_t> buffer);

    // Forwards the HMAC key from the keymaster TA to the fingerprint TA.
    virtual int sendHmacKeyToFpta() = 0;

    // Size of the trailing TA log buffer. FingerprintConfig zeroes this unless
    // persist.vendor.fingerprint.talog enables full TA logging.
    void setExtraLength(uint32_t length) { mExtraLength = length <= kMaxTaLogSize ? length : 0; }

    const std::string& name() const { return mName; }

  protected:
    virtual int doStartTa(TaName name) = 0;
    virtual int doCloseTa() = 0;
    virtual int doSendCommand(std::span<uint8_t> buffer) = 0;

    std::string mName;
    bool mStarted = false;
    uint32_t mExtraLength = 0;
};

}  // namespace fingerprint
}  // namespace android
