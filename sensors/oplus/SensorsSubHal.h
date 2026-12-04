/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <memory>
#include <mutex>
#include <set>
#include <vector>

#include <V2_1/SubHal.h>

#include <SensorsPlugin.h>

namespace android {
namespace hardware {
namespace sensors {
namespace V2_1 {
namespace subhal {
namespace implementation {
namespace oplus {

using ::android::hardware::sensors::V1_0::OperationMode;
using ::android::hardware::sensors::V1_0::RateLevel;
using ::android::hardware::sensors::V1_0::SharedMemInfo;
using ::android::hardware::sensors::V2_0::implementation::ScopedWakelock;
using ::android::hardware::sensors::V2_1::implementation::IHalProxyCallback;
using ::android::hardware::sensors::V2_1::implementation::ISensorsSubHal;

// Wraps the backend sub-HAL and passes requests and events through the registered plugins.
class SensorsSubHal : public ISensorsSubHal, public IHalProxyCallback, public PluginHost {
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

    // ISensorsCallback
    Return<void> onDynamicSensorsConnected(const hidl_vec<V1_0::SensorInfo>& sensor_infos) override;
    Return<void> onDynamicSensorsDisconnected(const hidl_vec<int32_t>& sensor_handles) override;
    Return<void> onDynamicSensorsConnected_2_1(
            const hidl_vec<V2_1::SensorInfo>& sensor_infos) override;

    // IHalProxyCallback
    void postEvents(const std::vector<Event>& events, ScopedWakelock wakelock) override;
    ScopedWakelock createScopedWakelock(bool lock) override;

    // PluginHost
    int32_t addSensor(SensorInfo info) override;
    void emitEvents(std::vector<Event> events) override;

  private:
    class BackendControl : public SensorsControl {
      public:
        explicit BackendControl(ISensorsSubHal* backend) : backend_(backend) {}

        Result activate(int32_t sensor_handle, bool enabled) override;
        Result batch(int32_t sensor_handle, int64_t sampling_period_ns,
                     int64_t max_report_latency_ns) override;
        Result flush(int32_t sensor_handle) override;

      private:
        ISensorsSubHal* backend_;
    };

    void loadPlugins();
    bool isVirtualSensor(int32_t sensor_handle) const;
    sp<IHalProxyCallback> halProxyCallback();

    ISensorsSubHal* backend_ = nullptr;
    std::unique_ptr<BackendControl> backend_control_;
    SensorsControl* head_ = nullptr;

    std::vector<std::unique_ptr<Plugin>> plugins_;
    std::set<int32_t> backend_handles_;
    std::vector<SensorInfo> virtual_sensors_;

    std::mutex callback_mutex_;
    sp<IHalProxyCallback> hal_proxy_callback_;
};

}  // namespace oplus
}  // namespace implementation
}  // namespace subhal
}  // namespace V2_1
}  // namespace sensors
}  // namespace hardware
}  // namespace android
