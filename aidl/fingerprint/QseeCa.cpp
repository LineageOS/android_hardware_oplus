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
#include <android-base/unique_fd.h>
#include <android/log.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>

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

android::base::unique_fd allocDmaBuf(size_t size, void** outMap) {
    BufferAllocator* allocator = bufferAllocator();
    if (allocator == nullptr) {
        LOG(ERROR) << "QseeCa: dmabuf allocator unavailable";
        return {};
    }
    android::base::unique_fd fd(DmabufHeapAlloc2(allocator, kQseecomHeapName, size, 0));
    if (!fd.ok()) {
        LOG(ERROR) << "QseeCa: DmabufHeapAlloc2(" << kQseecomHeapName << ") failed";
        return {};
    }
    void* map = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd.get(), 0);
    if (map == MAP_FAILED) {
        PLOG(ERROR) << "QseeCa: payload mmap failed for " << size << " bytes";
        return {};
    }
    *outMap = map;
    return fd;
}

// The TA appends diagnostic lines after the command. As in the vendor service,
// discard the TA's own debug and verbose messages.
void dumpTaLog(const void* payload, uint32_t cmdLength, uint32_t extraLength) {
    if (extraLength == 0 || !taLogRequested()) {
        return;
    }
    const auto* const base = static_cast<const uint8_t*>(payload);
    const char* line = reinterpret_cast<const char*>(base + cmdLength);
    // Bound parsing and printing while the transport lock is held.
    const char* const end = line + strnlen(line, std::min(extraLength, 4096u));
    for (int records = 0; records < 16 && line < end; ++records) {
        const char* const newline = static_cast<const char*>(memchr(line, '\n', end - line));
        if (newline == nullptr) {
            return;
        }
        const std::string_view text(line, newline - line);
        if (text.find("[D]") == std::string_view::npos &&
            text.find("[V]") == std::string_view::npos) {
            __android_log_print(ANDROID_LOG_VERBOSE, kTaLogTag, "%.*s",
                                static_cast<int>(text.size()), text.data());
        }
        line = newline + 1;
    }
}

int shutdownLocked(QSEECom_handle*& handle, const char* app) {
    if (handle == nullptr) return 0;
    const int ret = QSEECom_shutdown_app(&handle);
    if (ret == 0) {
        handle = nullptr;
    } else {
        LOG(ERROR) << "QseeCa: " << app << " TA shutdown failed: " << ret;
    }
    return ret;
}

}  // namespace

QseeCa::~QseeCa() {
    const int ret = closeTa();
    // If the last shutdown attempt leaves a handle, prevent an in-process
    // retry from starting another TA over the retained handle and its buffers.
    if (mHandle != nullptr || mKeymasterHandle != nullptr) {
        LOG(FATAL) << "QseeCa: TA handle retained after final shutdown: " << ret
                   << "; restarting HAL";
        std::abort();
    }
}

int QseeCa::doStartTa(TaName name) {
    std::lock_guard lock(mMutex);
    OperationWatchdog::Scope deadline("QseeCa: startup exceeded 30 seconds");
    const std::string_view ta = taNameToString(name);
    if (ta.empty()) {
        LOG(ERROR) << "QseeCa: invalid TA name";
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
        if (ret == 0) {
            LOG(WARNING) << "QseeCa: unusable handle or buffer for " << appName << " from " << path;
        } else {
            LOG(WARNING) << "QseeCa: failed to start " << appName << " from " << path << ": "
                         << ret;
        }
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
    std::lock_guard lock(mMutex);
    OperationWatchdog::Scope deadline("QseeCa: close exceeded 30 seconds");
    const int ret = shutdownLocked(mHandle, "fingerprint");
    const int keymasterRet = shutdownLocked(mKeymasterHandle, "keymaster");
    // Keep DMA storage alive while the fingerprint TA may still reference it.
    if (mHandle == nullptr) freePayloadBuffer();
    return ret != 0 ? ret : keymasterRet;
}

int QseeCa::managePayloadBuffer(uint32_t size) {
    if (size <= mPayloadSize) {
        return 0;
    }
    void* map = nullptr;
    auto fd = allocDmaBuf(size, &map);
    if (!fd.ok()) return -1;
    freePayloadBuffer();
    wipe(map, size);
    mPayloadFd = std::move(fd);
    mPayloadMap = map;
    mPayloadSize = size;
    return 0;
}

void QseeCa::freePayloadBuffer() {
    if (mPayloadMap != nullptr) {
        wipe(mPayloadMap, mPayloadSize);
        munmap(mPayloadMap, mPayloadSize);
    }
    mPayloadFd.reset();
    mPayloadMap = nullptr;
    mPayloadSize = 0;
}

int QseeCa::doSendCommand(std::span<uint8_t> buffer) {
    if (buffer.size() < sizeof(ta::Header) || buffer.size() > kMaxTaCommandSize) {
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

    std::lock_guard lock(mMutex);
    if (mHandle == nullptr) return -EINVAL;
    OperationWatchdog::Scope deadline("QseeCa: send exceeded 30 seconds");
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
    ifd.data[0].fd = mPayloadFd.get();
    ifd.data[0].cmd_buf_offset = offsetof(ta::SharedEnvelope, dmaAddressSlot);

    const int ret = QSEECom_send_modified_cmd(mHandle, shared, sizeof(envelope), shared,
                                              sizeof(envelope), &ifd);

    uint32_t status = 0;
    if (ret == 0) {
        memcpy(&envelope, shared, sizeof(envelope));
        status = envelope.status;
        dumpTaLog(payload, length, extra);
        memcpy(buffer.data(), payload, length);
    }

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
        return kTaDead;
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
        OperationWatchdog::Scope deadline("QseeCa: keymaster exchange exceeded 30 seconds");
        // Keep ownership of a handle when a prior shutdown failed. Do not start
        // another keymaster app until cleanup succeeds.
        const int oldHandleRet = shutdownLocked(mKeymasterHandle, "keymaster");
        if (oldHandleRet != 0) {
            return oldHandleRet;
        }
        const int startRet = QSEECom_start_app(&mKeymasterHandle, kKeymasterPath, kKeymasterTa,
                                               sizeof(ta::KeymasterHmacResponse));
        if (startRet != 0 || mKeymasterHandle == nullptr) {
            LOG(ERROR) << "QseeCa: cannot start keymaster TA";
            // Some providers may leave a partial handle on failure.
            (void)shutdownLocked(mKeymasterHandle, "keymaster");
            return startRet != 0 ? startRet : -EIO;
        }

        ta::KeymasterHmacRequest request = {};
        const int commandRet = QSEECom_send_cmd(mKeymasterHandle, &request, sizeof(request),
                                                &command.response, sizeof(command.response));
        const int shutdownRet = shutdownLocked(mKeymasterHandle, "keymaster");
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

    command.header.commandLength = sizeof(command);
    return doSendCommand(ta::bytes(command));
}

}  // namespace fingerprint
}  // namespace android
