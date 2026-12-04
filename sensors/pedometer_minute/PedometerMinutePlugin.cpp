/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include <algorithm>
#include <atomic>
#include <mutex>
#include <set>

#include <android-base/logging.h>

#include <SensorsPlugin.h>

namespace android {
namespace hardware {
namespace sensors {
namespace V2_1 {
namespace subhal {
namespace implementation {
namespace pedometer_minute {
namespace {

using oplus::PluginHost;
using oplus::Result;
using oplus::SensorInfo;

constexpr auto kTypePedometerMinute = static_cast<SensorType>(33171034);

// pedometer_minute reports roughly once per minute; request a slow rate and a long
// batch latency so the wakeup FIFO rarely has to wake the AP.
constexpr int64_t kPedometerMinuteSamplingPeriodNs = 1000000000LL;      // 1 s
constexpr int64_t kPedometerMinuteMaxReportLatencyNs = 600000000000LL;  // 10 min

bool IsStepSensorType(SensorType type) {
    return type == SensorType::STEP_COUNTER || type == SensorType::STEP_DETECTOR;
}

}  // anonymous namespace

// Stock keeps pedometer_minute active permanently (HealthService), which keeps the SEE accel
// stream feeding sns_pedometer. Without such a client, step_counter and step_detector miss
// steps, so hold it while any step sensor is active.
class PedometerMinutePlugin : public oplus::Plugin {
  public:
    const char* getName() const override { return "PedometerMinute"; }

    bool probe(const std::vector<SensorInfo>& sensors, PluginHost& /* host */) override {
        for (const auto& sensor : sensors) {
            if (IsStepSensorType(sensor.type)) {
                step_handles_.insert(sensor.sensorHandle);
            } else if (sensor.type == kTypePedometerMinute && pedometer_minute_handle_ < 0) {
                pedometer_minute_handle_ = sensor.sensorHandle;
            }
        }
        if (pedometer_minute_handle_ < 0 || step_handles_.empty()) {
            return false;
        }
        LOG(INFO) << "pedometer_minute handle " << pedometer_minute_handle_ << " for "
                  << step_handles_.size() << " step sensor(s)";
        return true;
    }

    void reset() override {
        std::lock_guard lock(mutex_);
        active_step_handles_.clear();
        pedometer_minute_physically_enabled_ = false;
        pedometer_minute_client_enabled_.store(false);
    }

    Result activate(int32_t sensor_handle, bool enabled) override {
        if (sensor_handle == pedometer_minute_handle_) {
            return activatePedometerMinute(enabled);
        }
        if (step_handles_.contains(sensor_handle)) {
            return activateStepSensor(sensor_handle, enabled);
        }
        return next().activate(sensor_handle, enabled);
    }

    void onEvents(std::vector<Event>& events) override {
        if (pedometer_minute_client_enabled_.load()) {
            return;
        }
        // Drop events (including flush completions) generated only by the keepalive.
        std::erase_if(events, [this](const auto& event) {
            return event.sensorHandle == pedometer_minute_handle_;
        });
    }

  private:
    Result activateStepSensor(int32_t sensor_handle, bool enabled) {
        std::lock_guard lock(mutex_);

        auto result = next().activate(sensor_handle, enabled);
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

    Result activatePedometerMinute(bool enabled) {
        std::lock_guard lock(mutex_);

        pedometer_minute_client_enabled_.store(enabled);
        auto result = applyPedometerMinuteState();
        if (result != Result::OK) {
            pedometer_minute_client_enabled_.store(!enabled);
        }
        return result;
    }

    // Must be called with mutex_ held.
    Result applyPedometerMinuteState() {
        const bool client_enabled = pedometer_minute_client_enabled_.load();
        const bool should_be_enabled = client_enabled || !active_step_handles_.empty();

        // While only the keepalive holds the sensor, (re)apply our own batch parameters,
        // e.g. after a real client that used different parameters went away.
        if (should_be_enabled && !client_enabled) {
            auto result = next().batch(pedometer_minute_handle_, kPedometerMinuteSamplingPeriodNs,
                                       kPedometerMinuteMaxReportLatencyNs);
            if (result != Result::OK) {
                LOG(WARNING) << "pedometer_minute keepalive batch failed: " << toString(result);
            }
        }

        if (should_be_enabled == pedometer_minute_physically_enabled_) {
            return Result::OK;
        }

        auto result = next().activate(pedometer_minute_handle_, should_be_enabled);
        if (result != Result::OK) {
            LOG(WARNING) << "pedometer_minute " << (should_be_enabled ? "activate" : "deactivate")
                         << " failed: " << toString(result);
            return result;
        }
        pedometer_minute_physically_enabled_ = should_be_enabled;
        LOG(INFO) << "pedometer_minute " << (should_be_enabled ? "enabled" : "disabled")
                  << " (client=" << client_enabled
                  << ", step sensors=" << active_step_handles_.size() << ")";
        return Result::OK;
    }

    std::set<int32_t> step_handles_;
    int32_t pedometer_minute_handle_ = -1;

    std::mutex mutex_;
    std::set<int32_t> active_step_handles_;
    bool pedometer_minute_physically_enabled_ = false;
    std::atomic_bool pedometer_minute_client_enabled_ = false;
};

}  // namespace pedometer_minute

namespace oplus {

std::unique_ptr<Plugin> CreatePedometerMinutePlugin() {
    return std::make_unique<pedometer_minute::PedometerMinutePlugin>();
}

}  // namespace oplus
}  // namespace implementation
}  // namespace subhal
}  // namespace V2_1
}  // namespace sensors
}  // namespace hardware
}  // namespace android
