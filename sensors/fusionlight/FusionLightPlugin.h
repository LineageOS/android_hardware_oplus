/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <atomic>
#include <deque>
#include <mutex>

#include <SensorsPlugin.h>

#include "FusionLightProcessor.h"

namespace android {
namespace hardware {
namespace sensors {
namespace V2_1 {
namespace subhal {
namespace implementation {
namespace fusionlight {

using oplus::PluginHost;
using oplus::Result;
using oplus::SensorInfo;

// Adds a light sensor computed from the under-screen high-PWM RGB sensor, sharing it with
// direct clients of the RGB sensor.
class FusionLightPlugin : public oplus::Plugin {
  public:
    FusionLightPlugin();

    const char* getName() const override { return "FusionLight"; }
    bool probe(const std::vector<SensorInfo>& sensors, PluginHost& host) override;
    void reset() override;
    void onEvents(std::vector<Event>& events) override;

    Result activate(int32_t sensor_handle, bool enabled) override;
    Result batch(int32_t sensor_handle, int64_t sampling_period_ns,
                 int64_t max_report_latency_ns) override;
    Result flush(int32_t sensor_handle) override;

  private:
    enum class Requester {
        kRaw,
        kFusionLight,
    };

    Result setEnabled(Requester requester, bool enabled);
    Result requestFlush(Requester requester);
    void emitFusionEvent(Event event);

    PluginHost* host_ = nullptr;
    FusionLightProcessor fusion_light_;
    int32_t high_pwm_handle_ = -1;
    int32_t fusion_light_handle_ = -1;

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
