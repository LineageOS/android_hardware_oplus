/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <aidl/vendor/lineage/accessories/Accessory.h>
#include <aidl/vendor/lineage/accessories/UeventListener.h>

#include <mutex>
#include <optional>
#include <string>

namespace aidl {
namespace vendor {
namespace lineage {
namespace accessories {

class OplusPen : public Accessory {
  public:
    OplusPen();
    OplusPen(const OplusPen&) = delete;

    ::ndk::ScopedAStatus setEnabled(bool enabled) override;

  protected:
    void onDataLinkStatusUpdated(const std::optional<DataLinkStatus>& dataLinkStatus) override;

  private:
    void onUevent(const UeventListener::Environment& environment);
    void updateLocked(bool isAttached, const std::optional<std::string>& address);
    void updateAccessoryInfoLocked(const std::optional<DataLinkStatus>& dataLinkStatus);

    std::mutex mMutex;
    bool mIsAttached = false;
    std::optional<std::string> mAddress;
    bool mEnabled = true;

    // Declared last, so its thread is stopped before the state it updates is destroyed
    UeventListener mListener;
};

}  // namespace accessories
}  // namespace lineage
}  // namespace vendor
}  // namespace aidl
