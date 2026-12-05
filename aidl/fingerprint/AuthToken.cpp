/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "AuthToken.h"

#include "Utils.h"

#include <algorithm>
#include <cstring>
#include <iterator>

using aidl::android::hardware::keymaster::HardwareAuthenticatorType;
using aidl::android::hardware::keymaster::HardwareAuthToken;

namespace android {
namespace fingerprint {

namespace {
// This is Gatekeeper's secure user ID, not the Android user/profile number.
// Preserve all its bits across the unsigned TA and signed AIDL representations.
uint64_t toTaUserId(int64_t userId) {
    return Utils::toTaOpaqueId(userId);
}

int64_t toAidlUserId(uint64_t userId) {
    return Utils::toAidlOpaqueId(userId);
}
}  // namespace

TaAuthToken toTaAuthToken(const HardwareAuthToken& hat) {
    hw_auth_token_t token = {};
    token.version = HW_AUTH_TOKEN_VERSION;
    token.challenge = Utils::toTaOpaqueId(hat.challenge);
    token.user_id = toTaUserId(hat.userId);
    token.authenticator_id = Utils::toTaOpaqueId(hat.authenticatorId);
    token.authenticator_type = __builtin_bswap32(static_cast<uint32_t>(hat.authenticatorType));
    token.timestamp = __builtin_bswap64(static_cast<uint64_t>(hat.timestamp.milliSeconds));
    memcpy(token.hmac, hat.mac.data(), std::min(hat.mac.size(), sizeof(token.hmac)));
    TaAuthToken packed = {};
    memcpy(packed.data(), &token, sizeof(token));
    return packed;
}

HardwareAuthToken fromTaAuthToken(const TaAuthToken& raw) {
    hw_auth_token_t token = {};
    memcpy(&token, raw.data(), sizeof(token));
    HardwareAuthToken hat = {};
    hat.challenge = Utils::toAidlOpaqueId(token.challenge);
    hat.userId = toAidlUserId(token.user_id);
    hat.authenticatorId = Utils::toAidlOpaqueId(token.authenticator_id);
    uint32_t authenticatorType = token.authenticator_type;
    uint64_t timestamp = token.timestamp;
    if (authenticatorType != HW_AUTH_FINGERPRINT) {
        authenticatorType = __builtin_bswap32(authenticatorType);
        timestamp = __builtin_bswap64(timestamp);
    }
    hat.authenticatorType = static_cast<HardwareAuthenticatorType>(authenticatorType);
    hat.timestamp.milliSeconds = static_cast<int64_t>(timestamp);
    hat.mac.assign(std::begin(token.hmac), std::end(token.hmac));
    return hat;
}

}  // namespace fingerprint
}  // namespace android
