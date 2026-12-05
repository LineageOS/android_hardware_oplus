/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "QseeCa.h"
#include "OperationWatchdog.h"
#include "QSEEComAPI.h"

#include "TaProtocol.h"

#include <BufferAllocator/BufferAllocatorWrapper.h>
#include <android-base/logging.h>
#include <android-base/properties.h>
#include <sys/mman.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace android {
namespace fingerprint {

namespace {

constexpr char kKeymasterTa[] = "keymaster64";
constexpr char kKeymasterPath[] = "odm/vendor/firmware";
constexpr uint32_t kQseeStartupBufferSize = 128;

// QSEECom dma-buf heap, as registered by the Qualcomm securemsm kernel driver.
constexpr char kQseecomHeapName[] = "qcom,qseecom";

uint32_t alignPage(uint32_t size) {
    const long value = getpagesize();
    if (value <= 0 || static_cast<uint64_t>(value) > UINT32_MAX) return 0;
    const auto pageSize = static_cast<uint32_t>(value);
    if ((pageSize & (pageSize - 1)) != 0 || size > UINT32_MAX - (pageSize - 1)) return 0;
    return (size + pageSize - 1) & ~(pageSize - 1);
}

void wipe(void* pointer, size_t size) {
    auto* bytes = static_cast<volatile uint8_t*>(pointer);
    while (size-- != 0) *bytes++ = 0;
}

// One host-owned copy of the opaque key-bearing reply. The command lives until
// forwarding returns; volatile erasure covers success and every early exit.
struct ScopedHmacPacket {
    ta::HmacKeyCommand command = ta::command<ta::HmacKeyCommand>();
    ScopedHmacPacket() = default;
    ScopedHmacPacket(const ScopedHmacPacket&) = delete;
    ScopedHmacPacket& operator=(const ScopedHmacPacket&) = delete;
    ~ScopedHmacPacket() { wipe(&command, sizeof(command)); }
};

BufferAllocator* bufferAllocator() {
    static BufferAllocator* allocator = CreateDmabufHeapBufferAllocator();
    return allocator;
}

int allocDmaBuf(size_t size, void** outMap) {
    BufferAllocator* allocator = bufferAllocator();
    if (allocator == nullptr) {
        LOG(ERROR) << "QseeCa: dmabuf allocator unavailable";
        return -1;
    }
    const int handleFd = DmabufHeapAlloc2(allocator, kQseecomHeapName, size, 0);
    if (handleFd < 0) {
        LOG(ERROR) << "QseeCa: DmabufHeapAlloc2(" << kQseecomHeapName << ") failed";
        return -1;
    }
    void* map = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, handleFd, 0);
    if (map == MAP_FAILED) {
        ::close(handleFd);
        return -1;
    }
    *outMap = map;
    return handleFd;
}

void freeDmaBuf(int fd, void* map, size_t size) {
    if (map != nullptr && map != MAP_FAILED) {
        munmap(map, size);
    }
    if (fd >= 0) {
        ::close(fd);
    }
}

// The TA writes its own log into the payload buffer right past the command.
// The vendor service prints those lines after every successful send, dropping
// the debug and verbose levels; they carry the TA's diagnostics, so they are
// the first thing to read when a command is rejected. On the success path they
// are a logd write per line in the middle of a capture sequence, so they are
// opt-in at initialization. Failed-status dumps also require a configured log
// area; changing the property requires restarting the service.
bool taLogEnabled() {
    static const bool enabled =
            ::android::base::GetBoolProperty("persist.vendor.fingerprint.talog", false);
    return enabled;
}

void dumpTaLog(const void* payload, uint32_t cmdLength, uint32_t extraLength) {
    if (extraLength < 1) {
        return;
    }
    const auto* const base = static_cast<const uint8_t*>(payload);
    const char* line = reinterpret_cast<const char*>(base + cmdLength);
    const char* const end = line + extraLength;
    while (line < end && *line != '\0') {
        const char* const newline = static_cast<const char*>(memchr(line, '\n', end - line));
        if (newline == nullptr) {
            return;
        }
        const std::string_view text(line, newline - line);
        if (text.find("[D]") == std::string_view::npos &&
            text.find("[V]") == std::string_view::npos) {
            LOG(INFO) << "[talog] " << text;
        }
        line = newline + 1;
    }
}

}  // namespace

QseeCa::QseeCa() : FpCa("qsee") {}

QseeCa::~QseeCa() {
    closeTa();
}

int QseeCa::doStartTa(TaName name) {
    std::lock_guard lock(mMutex);
    OperationWatchdog::Scope deadline("QseeCa: trusted call exceeded 30 seconds; restarting HAL");
    const std::string_view ta = taNameToString(name);
    if (ta.empty()) {
        LOG(ERROR) << "QseeCa: invalid TA index " << static_cast<int>(name);
        return -1;
    }
    const std::string appName(ta);
    for (const char* path : kTaFirmwarePaths) {
        QSEECom_handle* candidate = nullptr;
        const int ret =
                QSEECom_start_app(&candidate, path, appName.c_str(), kQseeStartupBufferSize);
        if (ret == 0 && candidate != nullptr && candidate->ion_sbuffer != nullptr) {
            mHandle = candidate;
            return 0;
        }
        LOG(WARNING) << "QseeCa: failed to start " << appName << " from " << path << ": " << ret;
        if (candidate != nullptr) {
            const int shutdownRet = QSEECom_shutdown_app(&candidate);
            if (shutdownRet != 0) {
                LOG(ERROR) << "QseeCa: failed-start handle cleanup failed: " << shutdownRet;
                mHandle = candidate;
                return shutdownRet;
            }
        }
    }
    LOG(ERROR) << "QseeCa: failed to load TA " << appName;
    return -1;
}

int QseeCa::doCloseTa() {
    std::lock_guard<std::mutex> lock(mMutex);
    OperationWatchdog::Scope deadline("QseeCa: trusted call exceeded 30 seconds; restarting HAL");
    int ret = 0;
    if (mHandle != nullptr) {
        ret = QSEECom_shutdown_app(&mHandle);
        if (ret != 0) {
            LOG(ERROR) << "QseeCa: fingerprint TA shutdown failed: " << ret;
        } else {
            mHandle = nullptr;
        }
    }
    const int keymasterRet = closeKeymasterAppLocked();
    if (ret == 0) {
        ret = keymasterRet;
    }
    // Keep DMA storage alive while the fingerprint TA may still reference it.
    if (mHandle == nullptr) {
        freePayloadBuffer();
    }
    return ret;
}

int QseeCa::closeKeymasterAppLocked() {
    if (mKeymasterHandle == nullptr) {
        return 0;
    }
    const int ret = QSEECom_shutdown_app(&mKeymasterHandle);
    if (ret != 0) {
        LOG(ERROR) << "QseeCa: keymaster TA shutdown failed: " << ret;
    } else {
        mKeymasterHandle = nullptr;
    }
    return ret;
}

int QseeCa::managePayloadBuffer(uint32_t size) {
    if (size <= mPayloadSize) {
        return 0;
    }
    void* map = nullptr;
    const int fd = allocDmaBuf(size, &map);
    if (fd < 0) {
        return -1;
    }
    freePayloadBuffer();
    wipe(map, size);
    mPayloadFd = fd;
    mPayloadMap = map;
    mPayloadSize = size;
    return 0;
}

void QseeCa::freePayloadBuffer() {
    if (mPayloadMap != nullptr) wipe(mPayloadMap, mPayloadSize);
    freeDmaBuf(mPayloadFd, mPayloadMap, mPayloadSize);
    mPayloadFd = -1;
    mPayloadMap = nullptr;
    mPayloadSize = 0;
}

int QseeCa::doSendCommand(std::span<uint8_t> buffer) {
    if (buffer.size() < sizeof(ta::Header) || buffer.size() > kMaxTaCommandSize ||
        mHandle == nullptr) {
        return -EINVAL;
    }

    ta::Header commandHeader = {};
    memcpy(&commandHeader, buffer.data(), sizeof(commandHeader));
    const uint32_t extra = commandHeader.extraLength;
    const uint32_t length = static_cast<uint32_t>(buffer.size());
    if (extra > kMaxTaLogSize || extra > UINT32_MAX - length) return -EOVERFLOW;
    const uint32_t total = extra + length;
    // The TA writes its response and log past the command itself, so the buffer
    // is rounded up to a page the way the vendor's allocator does. An
    // exact-size buffer is rejected by the TEE once the response outgrows it.
    const uint32_t allocated = alignPage(total);
    if (allocated == 0 || allocated < total) return -EOVERFLOW;

    std::lock_guard<std::mutex> lock(mMutex);
    OperationWatchdog::Scope deadline("QseeCa: trusted call exceeded 30 seconds; restarting HAL");
    if (managePayloadBuffer(allocated) != 0) {
        LOG(ERROR) << "QseeCa: payload allocation failed for command "
                   << static_cast<uint32_t>(commandHeader.command);
        return -1;
    }
    auto* payload = static_cast<uint8_t*>(mPayloadMap);
    // Allocation explicitly clears the dma-buf, and each returned call clears every byte
    // exposed to the TA. The unused cached tail therefore stays zero without
    // clearing the largest allocation again for each small command.
    memcpy(payload, buffer.data(), length);
    if (extra > 0) {
        payload[length] = '\0';
    }

    auto* shared = mHandle->ion_sbuffer;
    ta::SharedEnvelope envelope = {};
    envelope.payloadSize = total;
    memcpy(shared, &envelope, sizeof(envelope));

    QSEECom_ion_fd_info ifd = {};
    ifd.data[0].fd = mPayloadFd;
    ifd.data[0].cmd_buf_offset = offsetof(ta::SharedEnvelope, dmaAddressSlot);

    const int ret = QSEECom_send_modified_cmd(mHandle, shared, sizeof(envelope), shared,
                                              sizeof(envelope), &ifd);

    uint32_t status = 0;
    if (ret == 0) {
        memcpy(&envelope, shared, sizeof(envelope));
        status = envelope.status;
        if (status != 0 || taLogEnabled()) {
            dumpTaLog(payload, length, extra);
        }
    }

    if (ret == 0) memcpy(buffer.data(), payload, length);
    // The envelope exposes exactly total bytes. Clear that entire range even
    // on a transport error; the already-zero tail was never shared this call.
    wipe(payload, ret == 0 ? total : mPayloadSize);
    wipe(shared, sizeof(envelope));

    if (ret != 0) {
        LOG(ERROR) << "QseeCa: send_modified_cmd failed: " << ret
                   << " command=" << static_cast<uint32_t>(commandHeader.command);
        if (++mConsecutiveSendFailures >= 5) {
            LOG(FATAL) << "QseeCa: five consecutive transport failures; restarting HAL";
            std::abort();
        }
        return kTaSendFailed;
    }
    mConsecutiveSendFailures = 0;

    if (status != 0) {
        LOG(ERROR) << "QseeCa: TA status " << status
                   << " command=" << static_cast<uint32_t>(commandHeader.command);
        return static_cast<int>(status);
    }
    return 0;
}

int QseeCa::sendHmacKeyToFpta() {
    // Obtain the keymaster response and forward its complete payload to the
    // fingerprint TA. Layout/command provenance is documented in TaProtocol.h.
    ScopedHmacPacket packet;
    auto& command = packet.command;
    {
        std::lock_guard lock(mMutex);
        OperationWatchdog::Scope deadline(
                "QseeCa: trusted call exceeded 30 seconds; restarting HAL");
        // Keep ownership of a handle when a prior shutdown failed. Do not start
        // another keymaster app until cleanup succeeds.
        const int oldHandleRet = closeKeymasterAppLocked();
        if (oldHandleRet != 0) {
            return oldHandleRet;
        }
        const int startRet = QSEECom_start_app(&mKeymasterHandle, kKeymasterPath, kKeymasterTa,
                                               sizeof(ta::KeymasterHmacResponse));
        if (startRet != 0 || mKeymasterHandle == nullptr) {
            LOG(ERROR) << "QseeCa: cannot start keymaster TA";
            // Some providers may leave a partial handle on failure.
            (void)closeKeymasterAppLocked();
            return startRet != 0 ? startRet : -EIO;
        }

        ta::KeymasterHmacRequest request = {};
        const int commandRet = QSEECom_send_cmd(mKeymasterHandle, &request, sizeof(request),
                                                &command.response, sizeof(command.response));
        const int shutdownRet = closeKeymasterAppLocked();
        if (commandRet != 0) {
            LOG(ERROR) << "QseeCa: keymaster HMAC request failed: " << commandRet;
            return commandRet;
        }
        if (shutdownRet != 0) {
            // Do not forward a reply while the provider app remains open. The
            // next attempt retries cleanup; closeTa remains the final owner.
            return shutdownRet;
        }
    }

    LOG(INFO) << "QseeCa: keymaster HMAC reply offset=" << command.response.keyOffset
              << " len=" << command.response.keyLength;

    command.header.commandLength = sizeof(command);
    const int result = doSendCommand(ta::bytes(command));
    if (result != 0) {
        LOG(ERROR) << "QseeCa: HMAC key transfer failed: " << result;
        return result;
    }
    LOG(INFO) << "QseeCa: HMAC key transferred";
    return 0;
}

}  // namespace fingerprint
}  // namespace android
