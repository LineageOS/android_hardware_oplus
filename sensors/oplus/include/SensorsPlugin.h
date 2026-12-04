/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <memory>
#include <vector>

#include <V2_1/SubHal.h>

namespace android {
namespace hardware {
namespace sensors {
namespace V2_1 {
namespace subhal {
namespace implementation {
namespace oplus {

using ::android::hardware::sensors::V1_0::Result;
using ::android::hardware::sensors::V2_1::Event;
using ::android::hardware::sensors::V2_1::SensorInfo;

// Control requests travel from HalProxy through every plugin down to the backend sub-HAL.
class SensorsControl {
  public:
    virtual ~SensorsControl() = default;

    virtual Result activate(int32_t sensor_handle, bool enabled) = 0;
    virtual Result batch(int32_t sensor_handle, int64_t sampling_period_ns,
                         int64_t max_report_latency_ns) = 0;
    virtual Result flush(int32_t sensor_handle) = 0;
};

class PluginHost {
  public:
    virtual ~PluginHost() = default;

    // Adds a virtual sensor owned by the calling plugin and returns its handle.
    virtual int32_t addSensor(SensorInfo info) = 0;
    // Posts events straight to HalProxy, bypassing other plugins.
    virtual void emitEvents(std::vector<Event> events) = 0;
};

class Plugin : public SensorsControl {
  public:
    virtual const char* getName() const = 0;

    // Called once with the backend's sensors. Returning false unloads the plugin.
    virtual bool probe(const std::vector<SensorInfo>& sensors, PluginHost& host) = 0;

    // The backend is about to be (re)initialized, which disables all of its sensors.
    virtual void reset() {}

    // Events posted by the backend; the plugin closest to the backend sees them first.
    // Plugins may modify, drop or append events.
    virtual void onEvents(std::vector<Event>& /* events */) {}

    Result activate(int32_t sensor_handle, bool enabled) override {
        return next().activate(sensor_handle, enabled);
    }

    Result batch(int32_t sensor_handle, int64_t sampling_period_ns,
                 int64_t max_report_latency_ns) override {
        return next().batch(sensor_handle, sampling_period_ns, max_report_latency_ns);
    }

    Result flush(int32_t sensor_handle) override { return next().flush(sensor_handle); }

    void setNext(SensorsControl* next) { next_ = next; }

  protected:
    SensorsControl& next() { return *next_; }

  private:
    SensorsControl* next_ = nullptr;
};

// Plugin factories, defined by the plugin libraries.
std::unique_ptr<Plugin> CreateFusionLightPlugin();
std::unique_ptr<Plugin> CreatePedometerMinutePlugin();

}  // namespace oplus
}  // namespace implementation
}  // namespace subhal
}  // namespace V2_1
}  // namespace sensors
}  // namespace hardware
}  // namespace android
