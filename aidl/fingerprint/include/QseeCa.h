/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "FpCa.h"

#include <cstdint>
#include <mutex>
#include <span>

struct QSEECom_handle;

namespace android {
namespace fingerprint {

// QSEECom back end: transports fingerprint commands to the trusted application
// through the platform's QSEECom userspace API.
class QseeCa : public FpCa {
  public:
    QseeCa();
    ~QseeCa() override;

    int sendHmacKeyToFpta() override;

  protected:
    int doStartTa(TaName name) override;
    int doCloseTa() override;
    int doSendCommand(std::span<uint8_t> buffer) override;

  private:
    int closeKeymasterAppLocked();

    // Grows the cached payload buffer when a command needs more room. Kept
    // between commands because allocating one per round trip means an
    // allocation, an mmap and their teardown every time.
    int managePayloadBuffer(uint32_t size);
    void freePayloadBuffer();

    QSEECom_handle* mHandle = nullptr;
    QSEECom_handle* mKeymasterHandle = nullptr;

    // Serializes the shared QSEECom handle. Binder publishes cancellation;
    // the native/setup owner sends trusted Cancel after synchronous work returns.
    std::mutex mMutex;
    int mPayloadFd = -1;
    void* mPayloadMap = nullptr;
    uint32_t mPayloadSize = 0;
    unsigned int mConsecutiveSendFailures = 0;
};

}  // namespace fingerprint
}  // namespace android
