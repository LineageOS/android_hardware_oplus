/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "OplusPen"

#include "OplusPen.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/stringprintf.h>
#include <android-base/strings.h>

#include <vector>

using ::android::base::Join;
using ::android::base::ParseUint;
using ::android::base::ReadFileToString;
using ::android::base::StartsWith;
using ::android::base::StringPrintf;
using ::android::base::Trim;
using ::android::base::WriteStringToFile;

namespace aidl {
namespace vendor {
namespace lineage {
namespace accessories {

namespace {

const std::string kPencilDevPath = "/devices/virtual/oplus_wireless/pencil";
const std::string kPencilPresentPath = "/sys" + kPencilDevPath + "/present";
const std::string kPencilAddressPath = "/sys" + kPencilDevPath + "/ble_mac_addr";
const std::string kPencilUeventMatch = "DEVPATH=" + kPencilDevPath;

// Enables the pen scan of the touch panel
constexpr const char* kPenEnabledPath = "/proc/touchpanel/pencil_connected";

constexpr const char* kPencilStatusKey = "pencil_status";
constexpr const char* kPencilAddressKey = "pencil_addr";
constexpr const char* kPencilAttached = "1";

constexpr const char* kDefaultDisplayName = "Pen";

constexpr uint64_t kMaxAddress = 0xFFFFFFFFFFFF;
constexpr int kAddressOctets = 6;

std::string formatAddress(uint64_t address) {
    std::vector<std::string> octets;
    for (int octet = kAddressOctets - 1; octet >= 0; octet--) {
        octets.push_back(
                StringPrintf("%02X", static_cast<unsigned>((address >> (octet * 8)) & 0xFF)));
    }
    return Join(octets, ':');
}

// sysfs reports "0x<address>_(Time:<ms>ms)" while uevents carry the bare hex number
std::optional<std::string> parseAddress(const std::string& value) {
    std::string hex = value.substr(0, value.find('_'));
    if (!StartsWith(hex, "0x")) {
        hex.insert(0, "0x");
    }

    uint64_t address;
    if (!ParseUint(hex, &address, kMaxAddress) || address == 0) {
        return std::nullopt;
    }
    return formatAddress(address);
}

}  // anonymous namespace

OplusPen::OplusPen()
    : mListener(kPencilUeventMatch,
                [this](const UeventListener::Environment& environment) { onUevent(environment); }) {
    mAccessoryInfo = {
            .id = "active_pen:internal:1",
            .type = AccessoryType::ACTIVE_PEN,
            .supportsToggling = true,
            .status = AccessoryStatus::ENABLED,
            .displayName = kDefaultDisplayName,
            .firmwareVersion = std::nullopt,
            .batteryInfo = std::nullopt,
    };

    std::lock_guard lock(mMutex);

    // Uevents received while reading the initial state are applied after it
    mListener.start();

    std::string present, address;
    if (!ReadFileToString(kPencilPresentPath, &present) ||
        !ReadFileToString(kPencilAddressPath, &address)) {
        PLOG(ERROR) << "Failed to read the pen state from " << kPencilDevPath;
        return;
    }
    updateLocked(Trim(present) == kPencilAttached, parseAddress(address));
}

::ndk::ScopedAStatus OplusPen::setEnabled(bool enabled) {
    std::lock_guard lock(mMutex);

    if (!WriteStringToFile(enabled ? "1" : "0", kPenEnabledPath)) {
        PLOG(ERROR) << "Failed to write " << kPenEnabledPath;
        return ::ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }

    AccessoryStatus status = enabled ? AccessoryStatus::ENABLED : AccessoryStatus::DISABLED;
    if (status != mAccessoryInfo.status) {
        mAccessoryInfo.status = status;
        LOG(INFO) << "Pen " << (enabled ? "enabled" : "disabled");
        onAccessoryInfoUpdated();
    }

    return ::ndk::ScopedAStatus::ok();
}

void OplusPen::onDataLinkStatusUpdated() {
    std::lock_guard lock(mMutex);
    updateAccessoryInfoLocked();
}

void OplusPen::onUevent(const UeventListener::Environment& environment) {
    auto status = environment.find(kPencilStatusKey);
    if (status == environment.end()) {
        return;
    }
    auto address = environment.find(kPencilAddressKey);

    std::lock_guard lock(mMutex);
    updateLocked(status->second == kPencilAttached,
                 address != environment.end() ? parseAddress(address->second) : std::nullopt);
}

void OplusPen::updateLocked(bool isAttached, const std::optional<std::string>& address) {
    if (isAttached && address && address != mAddress) {
        mAddress = address;
        LOG(INFO) << "Pen address " << *mAddress;
        onRequestDataLinkConnection(DataLinkInfo{
                .type = DataLinkType::BLUETOOTH_LE,
                .id = *mAddress,
        });
    }

    if (isAttached != mIsAttached) {
        mIsAttached = isAttached;
        LOG(INFO) << "Pen " << (isAttached ? "attached" : "detached");
    }

    updateAccessoryInfoLocked();
}

void OplusPen::updateAccessoryInfoLocked() {
    AccessoryInfo info = mAccessoryInfo;
    std::optional<BatteryInfo> linkBattery =
            mDataLinkStatus ? mDataLinkStatus->batteryInfo : std::nullopt;

    // The pen charges while attached, the data link reports the level once connected
    if (mIsAttached) {
        info.batteryInfo = BatteryInfo{
                .status = BatteryStatus::CHARGING,
                .levelPercentage = linkBattery ? linkBattery->levelPercentage
                                               : BatteryInfo::BATTERY_LEVEL_UNKNOWN,
        };
    } else {
        info.batteryInfo = linkBattery;
    }

    info.displayName = mDataLinkStatus && !mDataLinkStatus->displayName.empty()
                               ? mDataLinkStatus->displayName
                               : kDefaultDisplayName;
    info.firmwareVersion = mDataLinkStatus ? mDataLinkStatus->firmwareVersion : std::nullopt;

    if (info != mAccessoryInfo) {
        mAccessoryInfo = info;
        onAccessoryInfoUpdated();
    }
}

}  // namespace accessories
}  // namespace lineage
}  // namespace vendor
}  // namespace aidl
