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
    updateAccessoryInfo([](AccessoryInfo& info) {
        info = {
                .id = "active_pen:internal:1",
                .type = AccessoryType::ACTIVE_PEN,
                .supportsToggling = true,
                .status = AccessoryStatus::DISCONNECTED,
                .dataLinkInfo = std::nullopt,
                .displayName = kDefaultDisplayName,
                .batteryInfo = std::nullopt,
                .firmwareVersion = std::nullopt,
        };
    });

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

    if (enabled != mEnabled) {
        mEnabled = enabled;
        LOG(INFO) << "Pen " << (enabled ? "enabled" : "disabled");
    }
    updateAccessoryInfoLocked(getDataLinkStatus());

    return ::ndk::ScopedAStatus::ok();
}

void OplusPen::onDataLinkStatusUpdated(const std::optional<DataLinkStatus>& dataLinkStatus) {
    std::lock_guard lock(mMutex);
    updateAccessoryInfoLocked(dataLinkStatus);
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
    bool newAddress = isAttached && address && address != mAddress;
    bool justAttached = isAttached && !mIsAttached;

    if (newAddress) {
        mAddress = address;
        LOG(INFO) << "Pen address " << *mAddress;
        updateAccessoryInfo([this](AccessoryInfo& info) {
            info.dataLinkInfo = DataLinkInfo{
                    .type = DataLinkType::BLUETOOTH_LE,
                    .id = *mAddress,
            };
        });
    }

    // Request on every attach too, so a pen the user unpaired gets paired again
    if (mAddress && (newAddress || justAttached)) {
        onRequestDataLinkConnection();
    }

    if (isAttached != mIsAttached) {
        mIsAttached = isAttached;
        LOG(INFO) << "Pen " << (isAttached ? "attached" : "detached");
    }

    updateAccessoryInfoLocked(getDataLinkStatus());
}

void OplusPen::updateAccessoryInfoLocked(const std::optional<DataLinkStatus>& dataLinkStatus) {
    AccessoryInfo current;
    getAccessoryInfo(&current);

    AccessoryInfo info = current;

    // The pen is only reported as connected once its Bluetooth LE link is up
    info.status = !dataLinkStatus ? AccessoryStatus::DISCONNECTED
                  : mEnabled      ? AccessoryStatus::ENABLED
                                  : AccessoryStatus::DISABLED;

    int32_t level = dataLinkStatus && dataLinkStatus->batteryInfo
                            ? dataLinkStatus->batteryInfo->levelPercentage
                            : BatteryInfo::BATTERY_LEVEL_UNKNOWN;
    if (level < 0 || level > 100) {
        level = BatteryInfo::BATTERY_LEVEL_UNKNOWN;
    }

    // The pen charges while attached, the data link reports the level once connected
    if (mIsAttached) {
        info.batteryInfo = BatteryInfo{
                .status = BatteryStatus::CHARGING,
                .levelPercentage = level,
        };
    } else if (level != BatteryInfo::BATTERY_LEVEL_UNKNOWN) {
        info.batteryInfo = BatteryInfo{
                .status = BatteryStatus::DISCHARGING,
                .levelPercentage = level,
        };
    } else {
        info.batteryInfo = std::nullopt;
    }

    info.displayName =
            dataLinkStatus && dataLinkStatus->displayName && !dataLinkStatus->displayName->empty()
                    ? *dataLinkStatus->displayName
                    : kDefaultDisplayName;
    info.firmwareVersion = dataLinkStatus ? dataLinkStatus->firmwareVersion : std::nullopt;

    if (info != current) {
        updateAccessoryInfo([&info](AccessoryInfo& accessoryInfo) {
            accessoryInfo.status = info.status;
            accessoryInfo.batteryInfo = info.batteryInfo;
            accessoryInfo.displayName = info.displayName;
            accessoryInfo.firmwareVersion = info.firmwareVersion;
        });
    }
}

}  // namespace accessories
}  // namespace lineage
}  // namespace vendor
}  // namespace aidl
