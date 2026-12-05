/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <cstdint>
#include <string>

namespace android {
namespace fingerprint {

enum class LockoutMode {
    None,
    Timed,
    Permanent,
    // The persisted state cannot be read or written. Authentication is refused
    // rather than run with a counter that silently restarted.
    Unavailable,
};

struct LockoutInfo {
    LockoutMode mode = LockoutMode::None;
    uint64_t remainingUs = 0;

    // Set once, on the query that observes a timed lockout running out.
    bool expired = false;
};

// Failed-attempt lockout of one sensor/user: every fifth failure starts a
// 30 second cooldown and the twentieth locks out permanently.
//
// Sessions are replaceable, so the counter is shared by every tracker of the
// same sensor/user and persisted in the user's fingerprint data directory. Only
// the count and whether a cooldown was incomplete are stored: a restarted HAL
// gives an incomplete cooldown a fresh interval rather than trusting a wall
// clock or carrying a boot-relative deadline into another boot.
// Filesystem persistence is not rollback-resistant trusted storage.
class LockoutTracker {
  public:
    enum class ResetReason { AuthenticationSucceeded, FrameworkRequest };

    LockoutTracker(int32_t sensorId, int32_t userId, std::string directory);

    // Current state. Ends a cooldown whose time has passed.
    LockoutInfo query();

    // Counts a non-match and returns the state it leads to.
    LockoutInfo recordFailedAttempt();

    // Clears and persists failed attempts. Only FrameworkRequest may repair
    // unavailable state; a failed persistence returns false.
    bool clearFailedAttempts(ResetReason reason);

  private:
    const int32_t mSensorId;
    const int32_t mUserId;
    const std::string mDirectory;
};

}  // namespace fingerprint
}  // namespace android
