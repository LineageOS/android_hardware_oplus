/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "AuthToken.h"

#include "Utils.h"

#include <endian.h>

#include <algorithm>
#include <bit>
#include <iterator>

using aidl::android::hardware::keymaster::HardwareAuthenticatorType;
using aidl::android::hardware::keymaster::HardwareAuthToken;

namespace android {
namespace fingerprint {

TaAuthToken toTaAuthToken(const HardwareAuthToken& hat) {
    hw_auth_token_t token = {};
    token.version = HW_AUTH_TOKEN_VERSION;
    token.challenge = Utils::toTaOpaqueId(hat.challenge);
    token.user_id = Utils::toTaOpaqueId(hat.userId);
    token.authenticator_id = Utils::toTaOpaqueId(hat.authenticatorId);
    token.authenticator_type = htobe32(static_cast<uint32_t>(hat.authenticatorType));
    token.timestamp = htobe64(static_cast<uint64_t>(hat.timestamp.milliSeconds));
    std::copy_n(hat.mac.begin(), std::min(hat.mac.size(), sizeof(token.hmac)), token.hmac);
    return std::bit_cast<TaAuthToken>(token);
}

HardwareAuthToken fromTaAuthToken(const TaAuthToken& raw) {
    const auto token = std::bit_cast<hw_auth_token_t>(raw);
    HardwareAuthToken hat = {};
    hat.challenge = Utils::toAidlOpaqueId(token.challenge);
    hat.userId = Utils::toAidlOpaqueId(token.user_id);
    hat.authenticatorId = Utils::toAidlOpaqueId(token.authenticator_id);
    uint32_t authenticatorType = token.authenticator_type;
    uint64_t timestamp = token.timestamp;
    if (authenticatorType != HW_AUTH_FINGERPRINT) {
        authenticatorType = be32toh(authenticatorType);
        timestamp = be64toh(timestamp);
    }
    hat.authenticatorType = static_cast<HardwareAuthenticatorType>(authenticatorType);
    hat.timestamp.milliSeconds = static_cast<int64_t>(timestamp);
    hat.mac.assign(std::begin(token.hmac), std::end(token.hmac));
    return hat;
}

}  // namespace fingerprint
}  // namespace android
