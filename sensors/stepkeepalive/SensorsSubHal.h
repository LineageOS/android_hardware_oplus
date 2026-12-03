/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <atomic>
#include <mutex>
#include <set>

#include <V2_1/SubHal.h>

namespace android {
namespace hardware {
namespace sensors {
namespace V2_1 {
namespace subhal {
namespace implementation {
namespace stepkeepalive {

using ::android::hardware::sensors::V1_0::OperationMode;
using ::android::hardware::sensors::V1_0::RateLevel;
using ::android::hardware::sensors::V1_0::Result;
using ::android::hardware::sensors::V1_0::SharedMemInfo;
using ::android::hardware::sensors::V2_0::implementation::ScopedWakelock;
using ::android::hardware::sensors::V2_1::Event;
using ::android::hardware::sensors::V2_1::implementation::IHalProxyCallback;
using ::android::hardware::sensors::V2_1::implementation::ISensorsSubHal;

// Sensorless sub-HAL that keeps the target's pedometer_minute sensor active while any step sensor
// is enabled. Stock keeps it active permanently via HealthService, which keeps the SEE accel
// stream feeding sns_pedometer. Without such a client, step_counter and step_detector stall
// during continuous walking and undercount. The target's initialize() and activate() vtable
// entries are hooked to track step sensors and to drop events only the keepalive asked for.
class SensorsSubHal : public ISensorsSubHal {
  public:
    SensorsSubHal();

    // ISensors
    Return<Result> setOperationMode(OperationMode mode) override;
    Return<Result> activate(int32_t sensor_handle, bool enabled) override;
    Return<Result> batch(int32_t sensor_handle, int64_t sampling_period_ns,
                         int64_t max_report_latency_ns) override;
    Return<Result> flush(int32_t sensor_handle) override;
    Return<void> registerDirectChannel(const SharedMemInfo& mem,
                                       ISensors::registerDirectChannel_cb callback) override;
    Return<Result> unregisterDirectChannel(int32_t channel_handle) override;
    Return<void> configDirectReport(int32_t sensor_handle, int32_t channel_handle, RateLevel rate,
                                    ISensors::configDirectReport_cb callback) override;
    Return<void> getSensorsList_2_1(ISensors::getSensorsList_2_1_cb callback) override;
    Return<Result> injectSensorData_2_1(const Event& event) override;

    // ISensorsSubHal
    Return<void> debug(const hidl_handle& fd, const hidl_vec<hidl_string>& args) override;
    const std::string getName() override;
    Return<Result> initialize(const sp<IHalProxyCallback>& hal_proxy_callback) override;

  private:
    class TargetCallback;

    using TargetInitializeFn = Return<Result> (*)(ISensorsSubHal*, const sp<IHalProxyCallback>&);
    using TargetActivateFn = Return<Result> (*)(ISensorsSubHal*, int32_t, bool);

    // Replacements installed into the target's vtable.
    static Return<Result> TargetInitialize(ISensorsSubHal* self,
                                           const sp<IHalProxyCallback>& hal_proxy_callback);
    static Return<Result> TargetActivate(ISensorsSubHal* self, int32_t sensor_handle, bool enabled);

    bool hookTarget();
    void findSensors();

    Result activateStepSensor(int32_t sensor_handle, bool enabled);
    Result activatePedometerMinute(bool enabled);
    Result applyPedometerMinuteState();
    void onTargetEvents(const std::vector<Event>& events, ScopedWakelock wakelock);

    sp<IHalProxyCallback> targetCallback();

    ISensorsSubHal* target_ = nullptr;
    TargetInitializeFn target_initialize_ = nullptr;
    TargetActivateFn target_activate_ = nullptr;

    std::mutex callback_mutex_;
    sp<IHalProxyCallback> target_callback_;

    std::mutex step_mutex_;
    std::set<int32_t> step_handles_;
    std::set<int32_t> active_step_handles_;
    int32_t pedometer_minute_handle_ = -1;
    bool pedometer_minute_physically_enabled_ = false;
    std::atomic_bool pedometer_minute_client_enabled_ = false;
};

}  // namespace stepkeepalive
}  // namespace implementation
}  // namespace subhal
}  // namespace V2_1
}  // namespace sensors
}  // namespace hardware
}  // namespace android
