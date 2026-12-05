/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "LockoutTracker.h"
#include "OperationWatchdog.h"

#include "Utils.h"

#include <android-base/logging.h>
#include <android-base/unique_fd.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cerrno>
#include <cstring>
#include <map>
#include <mutex>
#include <sstream>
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
        const ssize_t count =
                TEMP_FAILURE_RETRY(::write(fd, data.data() + offset, data.size() - offset));
        if (count < 0) return errno;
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
    const auto failWrite = [&temporary](int error) {
        ::unlink(temporary.c_str());
        LOG(ERROR) << "LockoutTracker: cannot persist lockout state: " << strerror(error);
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
        if (error == 0 && TEMP_FAILURE_RETRY(::fsync(fd)) != 0) error = errno;
    }

    // One close per successful open. Never retry close on EINTR on Linux.
    const int closeResult = ::close(fd);
    if (closeResult != 0 && error == 0) error = errno;
    if (error != 0) return failWrite(error);

    if (::rename(temporary.c_str(), path.c_str()) != 0) return failWrite(errno);

    const ::android::base::unique_fd directoryFd(
            ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!directoryFd.ok()) {
        PLOG(ERROR) << "LockoutTracker: cannot open lockout directory";
        return false;
    }
    if (TEMP_FAILURE_RETRY(::fsync(directoryFd.get())) != 0) {
        PLOG(ERROR) << "LockoutTracker: cannot sync lockout directory";
        return false;
    }
    return true;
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

    ::android::base::unique_fd fd(
            ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (fd.get() < 0) {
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
    int version = 0;
    int attempts = 0;
    int timed = 0;

    if (::fstat(fd.get(), &status) != 0) {
        PLOG(ERROR) << "LockoutTracker: cannot inspect persisted lockout state";
        return;
    }
    if (!S_ISREG(status.st_mode)) {
        LOG(ERROR) << "LockoutTracker: persisted lockout state is not a regular file";
        return;
    }

    while (used < sizeof(data) - 1) {
        const ssize_t count =
                TEMP_FAILURE_RETRY(::read(fd.get(), data + used, sizeof(data) - 1 - used));
        if (count < 0) {
            PLOG(ERROR) << "LockoutTracker: cannot read persisted lockout state";
            return;
        }
        if (count == 0) break;
        used += static_cast<size_t>(count);
    }

    if (used == 0 || used == sizeof(data) - 1) {
        LOG(ERROR) << "LockoutTracker: invalid persisted lockout state";
        return;
    }

    {
        std::istringstream input(std::string(data, used));
        if (!(input >> version >> attempts >> timed) || !(input >> std::ws).eof() ||
            !isValidState(version, attempts, timed)) {
            LOG(ERROR) << "LockoutTracker: invalid persisted lockout state";
            return;
        }
    }

    entry->attempts = attempts;
    entry->timed = timed != 0;
    entry->deadlineUs = entry->timed ? Utils::getBootTimeUs() + kTimedLockoutUs : 0;
    entry->storage = EntryState::Available;
}

// Both helpers require gMutex. The first use of a sensor/user reads its file.
Entry& loadEntry(int32_t sensorId, int32_t userId, const std::string& directory) {
    Entry& entry = gEntries[{sensorId, userId}];
    if (entry.storage == EntryState::Unloaded) {
        readState(statePath(directory, sensorId), &entry);
    }
    return entry;
}

bool saveEntry(int32_t sensorId, const std::string& directory, Entry& entry) {
    const bool success = writeState(directory, statePath(directory, sensorId), entry);
    entry.storage = success ? EntryState::Available : EntryState::Unavailable;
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
    if (!saveEntry(mSensorId, mDirectory, entry)) {
        return {LockoutMode::Unavailable};
    }
    return {LockoutMode::None, 0, true};
}

LockoutMode LockoutTracker::recordFailedAttempt() {
    OperationWatchdog::Scope deadline("LockoutTracker: state persistence exceeded 30 seconds");
    std::lock_guard<std::mutex> lock(gMutex);
    Entry& entry = loadEntry(mSensorId, mUserId, mDirectory);
    if (entry.storage != EntryState::Available) {
        return LockoutMode::Unavailable;
    }
    if (entry.attempts < kPermanentLockoutAttempts) {
        ++entry.attempts;
    }
    entry.timed = entry.attempts < kPermanentLockoutAttempts &&
                  entry.attempts % kTimedLockoutInterval == 0;
    entry.deadlineUs = entry.timed ? Utils::getBootTimeUs() + kTimedLockoutUs : 0;
    if (!saveEntry(mSensorId, mDirectory, entry)) {
        return LockoutMode::Unavailable;
    }
    if (entry.attempts == kPermanentLockoutAttempts) {
        return LockoutMode::Permanent;
    }
    return entry.timed ? LockoutMode::Timed : LockoutMode::None;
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
    return saveEntry(mSensorId, mDirectory, entry);
}

}  // namespace fingerprint
}  // namespace android
