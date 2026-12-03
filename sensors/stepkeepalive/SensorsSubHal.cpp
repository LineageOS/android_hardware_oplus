/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "SensorsSubHal.h"

#include <utility>

#include <android-base/logging.h>

#include <SubHalHook.h>

using ::android::hardware::sensors::V2_1::implementation::ISensorsSubHal;

namespace android {
namespace hardware {
namespace sensors {
namespace V2_1 {
namespace subhal {
namespace implementation {
namespace stepkeepalive {
namespace {

#ifdef BACKEND_SUBHAL_LIB_NAME
constexpr auto kLibName = BACKEND_SUBHAL_LIB_NAME;
#else
constexpr auto kLibName = "sensors.qsh.so";
#endif

constexpr auto kTypePedometerMinute = static_cast<SensorType>(33171034);

// pedometer_minute reports roughly once per minute; request a slow rate and a long
// batch latency so the wakeup FIFO rarely has to wake the AP.
constexpr int64_t kPedometerMinuteSamplingPeriodNs = 1000000000LL;      // 1 s
constexpr int64_t kPedometerMinuteMaxReportLatencyNs = 600000000000LL;  // 10 min

SensorsSubHal* gSubHal = nullptr;

bool IsStepSensorType(SensorType type) {
    return type == SensorType::STEP_COUNTER || type == SensorType::STEP_DETECTOR;
}

}  // anonymous namespace

// Callback handed to the target sub-HAL in place of the one HalProxy gave it. Everything is
// forwarded to HalProxy's callback, so the target's events keep its sub-HAL index.
class SensorsSubHal::TargetCallback : public IHalProxyCallback {
  public:
    explicit TargetCallback(SensorsSubHal* sub_hal) : sub_hal_(sub_hal) {}

    Return<void> onDynamicSensorsConnected(
            const hidl_vec<V1_0::SensorInfo>& sensor_infos) override {
        return sub_hal_->targetCallback()->onDynamicSensorsConnected(sensor_infos);
    }

    Return<void> onDynamicSensorsDisconnected(const hidl_vec<int32_t>& sensor_handles) override {
        return sub_hal_->targetCallback()->onDynamicSensorsDisconnected(sensor_handles);
    }

    Return<void> onDynamicSensorsConnected_2_1(
            const hidl_vec<V2_1::SensorInfo>& sensor_infos) override {
        return sub_hal_->targetCallback()->onDynamicSensorsConnected_2_1(sensor_infos);
    }

    void postEvents(const std::vector<Event>& events, ScopedWakelock wakelock) override {
        sub_hal_->onTargetEvents(events, std::move(wakelock));
    }

    ScopedWakelock createScopedWakelock(bool lock) override {
        return sub_hal_->targetCallback()->createScopedWakelock(lock);
    }

  private:
    SensorsSubHal* sub_hal_;
};

SensorsSubHal::SensorsSubHal() {
    gSubHal = this;
    if (!hookTarget()) {
        LOG(ERROR) << "Failed to hook " << kLibName << ", step keepalive is unavailable";
        return;
    }
    findSensors();
}

bool SensorsSubHal::hookTarget() {
    target_ = GetTargetSubHal(kLibName);
    if (target_ == nullptr) {
        return false;
    }

    Return<Result> (ISensorsSubHal::*initialize_pmf)(const sp<IHalProxyCallback>&) =
            &ISensorsSubHal::initialize;
    Return<Result> (ISensorsSubHal::*activate_pmf)(int32_t, bool) = &ISensorsSubHal::activate;

    VtableHook hooks[] = {
            {"initialize", GetVtableSlot(initialize_pmf),
             reinterpret_cast<void*>(&SensorsSubHal::TargetInitialize),
             reinterpret_cast<void**>(&target_initialize_)},
            {"activate", GetVtableSlot(activate_pmf),
             reinterpret_cast<void*>(&SensorsSubHal::TargetActivate),
             reinterpret_cast<void**>(&target_activate_)},
    };
    if (!InstallVtableHooks(target_, hooks)) {
        target_ = nullptr;
        return false;
    }
    return true;
}

void SensorsSubHal::findSensors() {
    std::lock_guard lock(step_mutex_);
    target_->getSensorsList_2_1([&](const auto& sensors) {
        for (const auto& sensor : sensors) {
            if (IsStepSensorType(sensor.type)) {
                step_handles_.insert(sensor.sensorHandle);
            } else if (sensor.type == kTypePedometerMinute && pedometer_minute_handle_ < 0) {
                pedometer_minute_handle_ = sensor.sensorHandle;
            }
        }
    });

    if (pedometer_minute_handle_ >= 0 && !step_handles_.empty()) {
        LOG(INFO) << "Step keepalive: pedometer_minute handle " << pedometer_minute_handle_
                  << " for " << step_handles_.size() << " step sensor(s)";
    } else {
        LOG(WARNING) << "Step keepalive disabled: pedometer_minute or step sensors not found";
        step_handles_.clear();
        pedometer_minute_handle_ = -1;
    }
}

Return<Result> SensorsSubHal::TargetInitialize(ISensorsSubHal* self,
                                               const sp<IHalProxyCallback>& hal_proxy_callback) {
    auto* sub_hal = gSubHal;
    {
        std::lock_guard lock(sub_hal->callback_mutex_);
        sub_hal->target_callback_ = hal_proxy_callback;
    }
    {
        // The target resets all of its sensors on initialize.
        std::lock_guard lock(sub_hal->step_mutex_);
        sub_hal->active_step_handles_.clear();
        sub_hal->pedometer_minute_physically_enabled_ = false;
        sub_hal->pedometer_minute_client_enabled_.store(false);
    }
    return sub_hal->target_initialize_(self, new TargetCallback(sub_hal));
}

Return<Result> SensorsSubHal::TargetActivate(ISensorsSubHal* self, int32_t sensor_handle,
                                             bool enabled) {
    auto* sub_hal = gSubHal;
    if (sensor_handle >= 0 && sensor_handle == sub_hal->pedometer_minute_handle_) {
        return sub_hal->activatePedometerMinute(enabled);
    }
    if (sub_hal->step_handles_.count(sensor_handle) != 0) {
        return sub_hal->activateStepSensor(sensor_handle, enabled);
    }
    return sub_hal->target_activate_(self, sensor_handle, enabled);
}

Result SensorsSubHal::activateStepSensor(int32_t sensor_handle, bool enabled) {
    std::lock_guard lock(step_mutex_);

    auto result = target_activate_(target_, sensor_handle, enabled);
    if (result != Result::OK) {
        return result;
    }

    if (enabled) {
        active_step_handles_.insert(sensor_handle);
    } else {
        active_step_handles_.erase(sensor_handle);
    }

    // Keepalive failures must not fail the step sensor request itself.
    applyPedometerMinuteState();
    return Result::OK;
}

Result SensorsSubHal::activatePedometerMinute(bool enabled) {
    std::lock_guard lock(step_mutex_);

    pedometer_minute_client_enabled_.store(enabled);
    auto result = applyPedometerMinuteState();
    if (result != Result::OK) {
        pedometer_minute_client_enabled_.store(!enabled);
    }
    return result;
}

// Must be called with step_mutex_ held.
Result SensorsSubHal::applyPedometerMinuteState() {
    if (pedometer_minute_handle_ < 0) {
        return Result::OK;
    }

    const bool client_enabled = pedometer_minute_client_enabled_.load();
    const bool keepalive_needed = !active_step_handles_.empty();
    const bool should_be_enabled = client_enabled || keepalive_needed;

    // While only the keepalive holds the sensor, (re)apply our own batch parameters,
    // e.g. after a real client that used different parameters went away.
    if (should_be_enabled && !client_enabled) {
        auto result = target_->batch(pedometer_minute_handle_, kPedometerMinuteSamplingPeriodNs,
                                     kPedometerMinuteMaxReportLatencyNs);
        if (result != Result::OK) {
            LOG(WARNING) << "pedometer_minute keepalive batch failed: " << toString(result);
        }
    }

    if (should_be_enabled == pedometer_minute_physically_enabled_) {
        return Result::OK;
    }

    auto result = target_activate_(target_, pedometer_minute_handle_, should_be_enabled);
    if (result != Result::OK) {
        LOG(WARNING) << "pedometer_minute " << (should_be_enabled ? "activate" : "deactivate")
                     << " failed: " << toString(result);
        return result;
    }
    pedometer_minute_physically_enabled_ = should_be_enabled;
    LOG(INFO) << "pedometer_minute " << (should_be_enabled ? "enabled" : "disabled")
              << " (client=" << client_enabled << ", step sensors=" << active_step_handles_.size()
              << ")";
    return Result::OK;
}

void SensorsSubHal::onTargetEvents(const std::vector<Event>& events, ScopedWakelock wakelock) {
    const auto callback = targetCallback();
    const int32_t pedometer_minute_handle = pedometer_minute_handle_;
    if (pedometer_minute_handle < 0 || pedometer_minute_client_enabled_.load()) {
        callback->postEvents(events, std::move(wakelock));
        return;
    }

    // Swallow events (including flush completions) generated only by the keepalive.
    std::vector<Event> output;
    output.reserve(events.size());
    for (const auto& event : events) {
        if (event.sensorHandle != pedometer_minute_handle) {
            output.push_back(event);
        }
    }

    if (!output.empty()) {
        callback->postEvents(output, std::move(wakelock));
    }
}

sp<IHalProxyCallback> SensorsSubHal::targetCallback() {
    std::lock_guard lock(callback_mutex_);
    return target_callback_;
}

Return<Result> SensorsSubHal::setOperationMode(OperationMode /* mode */) {
    // HalProxy reverts every sub-HAL if one rejects a mode, so accept them all.
    return Result::OK;
}

Return<Result> SensorsSubHal::activate(int32_t /* sensor_handle */, bool /* enabled */) {
    return Result::BAD_VALUE;
}

Return<Result> SensorsSubHal::batch(int32_t /* sensor_handle */, int64_t /* sampling_period_ns */,
                                    int64_t /* max_report_latency_ns */) {
    return Result::BAD_VALUE;
}

Return<Result> SensorsSubHal::flush(int32_t /* sensor_handle */) {
    return Result::BAD_VALUE;
}

Return<void> SensorsSubHal::registerDirectChannel(const SharedMemInfo& /* mem */,
                                                  ISensors::registerDirectChannel_cb callback) {
    callback(Result::INVALID_OPERATION, -1);
    return Void();
}

Return<Result> SensorsSubHal::unregisterDirectChannel(int32_t /* channel_handle */) {
    return Result::INVALID_OPERATION;
}

Return<void> SensorsSubHal::configDirectReport(int32_t /* sensor_handle */,
                                               int32_t /* channel_handle */, RateLevel /* rate */,
                                               ISensors::configDirectReport_cb callback) {
    callback(Result::INVALID_OPERATION, 0);
    return Void();
}

Return<void> SensorsSubHal::getSensorsList_2_1(ISensors::getSensorsList_2_1_cb callback) {
    callback({});
    return Void();
}

Return<Result> SensorsSubHal::injectSensorData_2_1(const Event& /* event */) {
    return Result::INVALID_OPERATION;
}

Return<void> SensorsSubHal::debug(const hidl_handle& /* fd */,
                                  const hidl_vec<hidl_string>& /* args */) {
    return Void();
}

const std::string SensorsSubHal::getName() {
    return "StepKeepalive-SubHal";
}

Return<Result> SensorsSubHal::initialize(const sp<IHalProxyCallback>& /* hal_proxy_callback */) {
    return Result::OK;
}

}  // namespace stepkeepalive
}  // namespace implementation
}  // namespace subhal
}  // namespace V2_1
}  // namespace sensors
}  // namespace hardware
}  // namespace android

ISensorsSubHal* sensorsHalGetSubHal_2_1(uint32_t* version) {
    static ::android::hardware::sensors::V2_1::subhal::implementation::stepkeepalive::SensorsSubHal
            sub_hal;
    *version = SUB_HAL_2_1_VERSION;
    return &sub_hal;
}
