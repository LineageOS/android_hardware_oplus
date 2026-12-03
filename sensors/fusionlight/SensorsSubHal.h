/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <atomic>
#include <deque>
#include <mutex>

#include <V2_1/SubHal.h>

#include "FusionLightProcessor.h"

namespace android {
namespace hardware {
namespace sensors {
namespace V2_1 {
namespace subhal {
namespace implementation {
namespace fusionlight {

using ::android::hardware::sensors::V1_0::OperationMode;
using ::android::hardware::sensors::V1_0::RateLevel;
using ::android::hardware::sensors::V1_0::Result;
using ::android::hardware::sensors::V1_0::SharedMemInfo;
using ::android::hardware::sensors::V2_0::implementation::ScopedWakelock;
using ::android::hardware::sensors::V2_1::Event;
using ::android::hardware::sensors::V2_1::implementation::IHalProxyCallback;
using ::android::hardware::sensors::V2_1::implementation::ISensorsSubHal;

// Standalone sub-HAL exposing the FusionLight sensor. The high-PWM RGB sensor it's computed from
// belongs to another sub-HAL (the target); its initialize(), activate() and flush() vtable entries
// are hooked so that its events can be tapped and the RGB sensor shared with the framework.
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
    enum class Requester {
        kRaw,
        kFusionLight,
    };

    class TargetCallback;

    using TargetInitializeFn = Return<Result> (*)(ISensorsSubHal*, const sp<IHalProxyCallback>&);
    using TargetActivateFn = Return<Result> (*)(ISensorsSubHal*, int32_t, bool);
    using TargetFlushFn = Return<Result> (*)(ISensorsSubHal*, int32_t);

    // Replacements installed into the target's vtable.
    static Return<Result> TargetInitialize(ISensorsSubHal* self,
                                           const sp<IHalProxyCallback>& hal_proxy_callback);
    static Return<Result> TargetActivate(ISensorsSubHal* self, int32_t sensor_handle, bool enabled);
    static Return<Result> TargetFlush(ISensorsSubHal* self, int32_t sensor_handle);

    bool hookTarget();
    void findSensors();

    Return<Result> setEnabled(Requester requester, bool enabled);
    Return<Result> requestFlush(Requester requester);
    void onTargetEvents(const std::vector<Event>& events, ScopedWakelock wakelock);
    void emitFusionEvent(Event event);

    sp<IHalProxyCallback> targetCallback();
    sp<IHalProxyCallback> fusionLightCallback();

    ISensorsSubHal* target_ = nullptr;
    TargetInitializeFn target_initialize_ = nullptr;
    TargetActivateFn target_activate_ = nullptr;
    TargetFlushFn target_flush_ = nullptr;

    std::mutex callback_mutex_;
    sp<IHalProxyCallback> target_callback_;
    sp<IHalProxyCallback> fusion_light_callback_;

    FusionLightProcessor fusion_light_;
    SensorInfo fusion_light_info_;
    bool fusion_light_available_ = false;
    int32_t high_pwm_handle_ = -1;

    std::mutex control_mutex_;
    std::mutex flush_call_mutex_;
    std::mutex flush_mutex_;
    std::deque<Requester> pending_flushes_;
    bool raw_enabled_ = false;
    std::atomic_bool fusion_light_enabled_ = false;
};

}  // namespace fusionlight
}  // namespace implementation
}  // namespace subhal
}  // namespace V2_1
}  // namespace sensors
}  // namespace hardware
}  // namespace android
