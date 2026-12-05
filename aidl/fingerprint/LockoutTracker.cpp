/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "LockoutTracker.h"
#include "OperationWatchdog.h"

#include "Utils.h"

#include <android-base/logging.h>

#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <cstring>
#include <map>
#include <mutex>
#include <sstream>
#include <sys/stat.h>
#include <utility>

namespace android {
namespace fingerprint {

namespace {
constexpr int kTimedLockoutInterval = 5;
constexpr int kPermanentLockoutAttempts = 20;
constexpr uint64_t kTimedLockoutUs = 30'000'000;
constexpr int kStateVersion = 1;

enum class EntryState { Unloaded, Available, Unavailable };

struct Entry {
    int attempts = 0;
    bool timed = false;
    uint64_t deadlineUs = 0;
    EntryState storage = EntryState::Unloaded;
};

std::mutex gMutex;
std::map<std::pair<int32_t, int32_t>, Entry> gEntries;

std::string statePath(const std::string& directory, int32_t sensorId) {
    return directory + "/.uff-lockout-" + std::to_string(sensorId);
}

// Zero means complete; otherwise return the first positive errno.
int writeFully(int fd, const std::string& data) {
    size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t count = ::write(fd, data.data() + offset, data.size() - offset);
        if (count < 0) {
            const int error = errno;
            if (error == EINTR) continue;
            return error;
        }
        if (count == 0) return EIO;
        offset += static_cast<size_t>(count);
    }
    return 0;
}

// Replaces the state file atomically and makes the rename durable.
bool writeState(const std::string& directory, const std::string& path, const Entry& entry) {
    const std::string temporary = path + ".tmp";
    const std::string data = std::to_string(kStateVersion) + " " + std::to_string(entry.attempts) +
                             " " + (entry.timed ? "1\n" : "0\n");
    const auto failWrite = [&temporary, &path](int error) {
        ::unlink(temporary.c_str());
        LOG(ERROR) << "LockoutTracker: cannot write " << path << ": " << strerror(error);
        return false;
    };

    // Validate an existing temporary object before truncating it.
    const int fd = ::open(temporary.c_str(),
                          O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    if (fd < 0) return failWrite(errno);

    struct stat status = {};
    int error = 0;
    if (::fstat(fd, &status) != 0) {
        error = errno;
    } else if (!S_ISREG(status.st_mode) || status.st_nlink != 1) {
        error = EINVAL;
    } else if (::ftruncate(fd, 0) != 0) {
        error = errno;
    } else {
        error = writeFully(fd, data);
        // Attempt fsync after a data-write failure; preserve the first error.
        const int syncResult = ::fsync(fd);
        if (syncResult != 0 && error == 0) error = errno;
    }

    // One close per successful open. Never retry close on EINTR on Linux.
    const int closeResult = ::close(fd);
    if (closeResult != 0 && error == 0) error = errno;
    if (error != 0) return failWrite(error);

    if (::rename(temporary.c_str(), path.c_str()) != 0) return failWrite(errno);

    const int directoryFd = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directoryFd < 0) {
        LOG(ERROR) << "LockoutTracker: cannot open lockout directory " << directory << ": "
                   << strerror(errno);
        return false;
    }
    const int directorySyncResult = ::fsync(directoryFd);
    const int directoryError = directorySyncResult == 0 ? 0 : errno;
    ::close(directoryFd);
    if (directoryError != 0) {
        LOG(ERROR) << "LockoutTracker: cannot sync lockout directory " << directory << ": "
                   << strerror(directoryError);
    }
    return directoryError == 0;
}

// A cooldown can only have been left running at a multiple of the interval
// below the permanent threshold.
bool isValidState(int version, int attempts, int timed) {
    if (version != kStateVersion || attempts < 0 || attempts > kPermanentLockoutAttempts ||
        (timed != 0 && timed != 1)) {
        return false;
    }
    return timed == 0 || (attempts != 0 && attempts != kPermanentLockoutAttempts &&
                          attempts % kTimedLockoutInterval == 0);
}

void readState(const std::string& path, Entry* entry) {
    // Treat the state as unavailable until we prove it is missing or valid.
    entry->storage = EntryState::Unavailable;

    const int fd =
            ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        const int error = errno;
        if (error == ENOENT) {
            // A missing file means no failed attempts have been persisted yet.
            entry->storage = EntryState::Available;
        } else {
            LOG(ERROR) << "LockoutTracker: cannot open persisted lockout state: "
                       << strerror(error);
        }
        return;
    }

    struct stat status = {};
    char data[128] = {};
    size_t used = 0;
    ssize_t count = 0;
    int version = 0;
    int attempts = 0;
    int timed = 0;

    if (::fstat(fd, &status) != 0) {
        const int error = errno;
        LOG(ERROR) << "LockoutTracker: cannot inspect persisted lockout state: "
                   << strerror(error);
        goto on_error;
    }
    if (!S_ISREG(status.st_mode)) {
        LOG(ERROR) << "LockoutTracker: persisted lockout state is not a regular file";
        goto on_error;
    }

    while (used < sizeof(data) - 1) {
        do {
            count = ::read(fd, data + used, sizeof(data) - 1 - used);
        } while (count < 0 && errno == EINTR);

        if (count < 0) {
            const int error = errno;
            LOG(ERROR) << "LockoutTracker: cannot read persisted lockout state: "
                       << strerror(error);
            goto on_error;
        }
        if (count == 0) break;
        used += static_cast<size_t>(count);
    }

    if (used == 0 || used == sizeof(data) - 1) {
        LOG(ERROR) << "LockoutTracker: invalid persisted lockout state";
        goto on_error;
    }

    {
        std::istringstream input(std::string(data, used));
        if (!(input >> version >> attempts >> timed) || !(input >> std::ws).eof() ||
            !isValidState(version, attempts, timed)) {
            LOG(ERROR) << "LockoutTracker: invalid persisted lockout state";
            goto on_error;
        }
    }

    ::close(fd);
    entry->attempts = attempts;
    entry->timed = timed != 0;
    entry->deadlineUs = entry->timed ? Utils::getBootTimeUs() + kTimedLockoutUs : 0;
    entry->storage = EntryState::Available;
    return;

on_error:
    ::close(fd);
    entry->storage = EntryState::Unavailable;
}

// Both helpers require gMutex. The first use of a sensor/user reads its file.
Entry& loadEntry(int32_t sensorId, int32_t userId, const std::string& directory) {
    Entry& entry = gEntries[{sensorId, userId}];
    if (entry.storage == EntryState::Unloaded) {
        entry.storage = EntryState::Unavailable;
        readState(statePath(directory, sensorId), &entry);
    }
    return entry;
}

bool saveEntry(int32_t sensorId, int32_t userId, const std::string& directory, Entry* entry) {
    const bool success = writeState(directory, statePath(directory, sensorId), *entry);
    entry->storage = success ? EntryState::Available : EntryState::Unavailable;
    if (!success) {
        LOG(ERROR) << "LockoutTracker: cannot persist lockout for sensor " << sensorId << ", user "
                   << userId;
    }
    return success;
}
}  // namespace

LockoutTracker::LockoutTracker(int32_t sensorId, int32_t userId, std::string directory)
    : mSensorId(sensorId), mUserId(userId), mDirectory(std::move(directory)) {}

LockoutInfo LockoutTracker::query() {
    OperationWatchdog::Scope deadline("LockoutTracker: state query exceeded 30 seconds");
    std::lock_guard<std::mutex> lock(gMutex);
    Entry& entry = loadEntry(mSensorId, mUserId, mDirectory);
    if (entry.storage != EntryState::Available) {
        return {LockoutMode::Unavailable};
    }
    if (entry.attempts >= kPermanentLockoutAttempts) {
        return {LockoutMode::Permanent};
    }
    if (!entry.timed) {
        return {};
    }
    const uint64_t now = Utils::getBootTimeUs();
    if (now < entry.deadlineUs) {
        return {LockoutMode::Timed, entry.deadlineUs - now};
    }
    entry.timed = false;
    entry.deadlineUs = 0;
    if (!saveEntry(mSensorId, mUserId, mDirectory, &entry)) {
        return {LockoutMode::Unavailable};
    }
    return {LockoutMode::None, 0, true};
}

LockoutInfo LockoutTracker::recordFailedAttempt() {
    OperationWatchdog::Scope deadline("LockoutTracker: state persistence exceeded 30 seconds");
    std::lock_guard<std::mutex> lock(gMutex);
    Entry& entry = loadEntry(mSensorId, mUserId, mDirectory);
    if (entry.storage != EntryState::Available) {
        return {LockoutMode::Unavailable};
    }
    if (entry.attempts < kPermanentLockoutAttempts) {
        ++entry.attempts;
    }
    entry.timed = entry.attempts < kPermanentLockoutAttempts &&
                  entry.attempts % kTimedLockoutInterval == 0;
    entry.deadlineUs = entry.timed ? Utils::getBootTimeUs() + kTimedLockoutUs : 0;
    if (!saveEntry(mSensorId, mUserId, mDirectory, &entry)) {
        return {LockoutMode::Unavailable};
    }
    if (entry.attempts == kPermanentLockoutAttempts) {
        return {LockoutMode::Permanent};
    }
    return entry.timed ? LockoutInfo{LockoutMode::Timed, kTimedLockoutUs} : LockoutInfo{};
}

bool LockoutTracker::clearFailedAttempts(ResetReason reason) {
    OperationWatchdog::Scope deadline("LockoutTracker: state reset exceeded 30 seconds");
    std::lock_guard<std::mutex> lock(gMutex);
    Entry& entry = loadEntry(mSensorId, mUserId, mDirectory);
    if (entry.storage != EntryState::Available && reason != ResetReason::FrameworkRequest) {
        return false;
    }
    if (entry.storage == EntryState::Available && entry.attempts == 0 && !entry.timed) {
        return true;
    }
    entry.attempts = 0;
    entry.timed = false;
    entry.deadlineUs = 0;
    return saveEntry(mSensorId, mUserId, mDirectory, &entry);
}

}  // namespace fingerprint
}  // namespace android
