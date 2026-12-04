/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "FusionLightPlugin.h"

#include <algorithm>
#include <utility>

#include <android-base/logging.h>
#include <hardware/sensors.h>

using ::android::hardware::sensors::V1_0::MetaDataEventType;
using ::android::hardware::sensors::V1_0::SensorFlagBits;

namespace android {
namespace hardware {
namespace sensors {
namespace V2_1 {
namespace subhal {
namespace implementation {
namespace fusionlight {
namespace {

constexpr auto kTypeUnderScreenRgbSensor = static_cast<SensorType>(33171070);
constexpr auto kTypeMainFusionConfigSensor = static_cast<SensorType>(33171042);

}  // anonymous namespace

FusionLightPlugin::FusionLightPlugin()
    : fusion_light_([this](Event event) { emitFusionEvent(std::move(event)); }) {}

bool FusionLightPlugin::probe(const std::vector<SensorInfo>& sensors, PluginHost& host) {
    const auto high_pwm = std::find_if(sensors.begin(), sensors.end(), [](const auto& sensor) {
        return sensor.type == kTypeUnderScreenRgbSensor;
    });
    if (high_pwm == sensors.end()) {
        return false;
    }

    const auto main_profile_sensor = std::find_if(
            sensors.begin(), sensors.end(),
            [](const auto& sensor) { return sensor.type == kTypeMainFusionConfigSensor; });
    const auto profile_sensor =
            main_profile_sensor == sensors.end() ? high_pwm : main_profile_sensor;

    SensorInfo info = *high_pwm;
    info.name = "Oplus FusionLight Sensor";
    info.type = SensorType::LIGHT;
    info.typeAsString = "";
    info.flags &= ~(static_cast<uint32_t>(SensorFlagBits::MASK_DIRECT_REPORT) |
                    static_cast<uint32_t>(SensorFlagBits::MASK_DIRECT_CHANNEL));

    host_ = &host;
    high_pwm_handle_ = high_pwm->sensorHandle;
    fusion_light_handle_ = host.addSensor(std::move(info));
    fusion_light_.initialize(profile_sensor->name.c_str());
    LOG(INFO) << "Added FusionLight sensor " << fusion_light_handle_
              << " backed by high-PWM RGB sensor " << high_pwm_handle_;
    return true;
}

void FusionLightPlugin::reset() {
    {
        std::lock_guard lock(control_mutex_);
        raw_enabled_ = false;
        fusion_light_enabled_.store(false);
        fusion_light_.setEnabled(false);
    }
    {
        std::lock_guard lock(flush_mutex_);
        pending_flushes_.clear();
    }
}

Result FusionLightPlugin::activate(int32_t sensor_handle, bool enabled) {
    if (sensor_handle == fusion_light_handle_) {
        return setEnabled(Requester::kFusionLight, enabled);
    }
    if (sensor_handle == high_pwm_handle_) {
        return setEnabled(Requester::kRaw, enabled);
    }
    return next().activate(sensor_handle, enabled);
}

Result FusionLightPlugin::batch(int32_t sensor_handle, int64_t sampling_period_ns,
                                int64_t max_report_latency_ns) {
    if (sensor_handle == fusion_light_handle_) {
        sensor_handle = high_pwm_handle_;
    }
    return next().batch(sensor_handle, sampling_period_ns, max_report_latency_ns);
}

Result FusionLightPlugin::flush(int32_t sensor_handle) {
    if (sensor_handle == fusion_light_handle_) {
        return requestFlush(Requester::kFusionLight);
    }
    if (sensor_handle == high_pwm_handle_) {
        return requestFlush(Requester::kRaw);
    }
    return next().flush(sensor_handle);
}

Result FusionLightPlugin::setEnabled(Requester requester, bool enabled) {
    std::lock_guard lock(control_mutex_);

    const bool fusion_light_request = requester == Requester::kFusionLight;
    const bool fusion_light_enabled = fusion_light_enabled_.load();
    const bool currently_enabled = fusion_light_request ? fusion_light_enabled : raw_enabled_;
    if (currently_enabled == enabled) {
        return Result::OK;
    }

    const bool was_physically_enabled = raw_enabled_ || fusion_light_enabled;
    const bool should_be_physically_enabled =
            fusion_light_request ? raw_enabled_ || enabled : enabled || fusion_light_enabled;
    if (was_physically_enabled != should_be_physically_enabled) {
        auto result = next().activate(high_pwm_handle_, should_be_physically_enabled);
        if (result != Result::OK) {
            return result;
        }
    }

    if (fusion_light_request) {
        fusion_light_enabled_.store(enabled);
        fusion_light_.setEnabled(enabled);
    } else {
        raw_enabled_ = enabled;
    }
    return Result::OK;
}

Result FusionLightPlugin::requestFlush(Requester requester) {
    std::lock_guard flush_call_lock(flush_call_mutex_);
    {
        std::lock_guard lock(control_mutex_);
        const bool enabled =
                requester == Requester::kFusionLight ? fusion_light_enabled_.load() : raw_enabled_;
        if (!enabled) {
            return Result::BAD_VALUE;
        }
    }

    {
        std::lock_guard lock(flush_mutex_);
        pending_flushes_.push_back(requester);
    }

    auto result = next().flush(high_pwm_handle_);
    if (result != Result::OK) {
        std::lock_guard lock(flush_mutex_);
        if (!pending_flushes_.empty()) {
            pending_flushes_.pop_back();
        }
    }
    return result;
}

void FusionLightPlugin::onEvents(std::vector<Event>& events) {
    std::vector<Event> output;
    output.reserve(events.size());

    for (auto& event : events) {
        if (event.sensorType == SensorType::META_DATA &&
            event.u.meta.what == MetaDataEventType::META_DATA_FLUSH_COMPLETE &&
            event.sensorHandle == high_pwm_handle_) {
            Requester requester = Requester::kRaw;
            {
                std::lock_guard lock(flush_mutex_);
                if (!pending_flushes_.empty()) {
                    requester = pending_flushes_.front();
                    pending_flushes_.pop_front();
                }
            }
            if (requester == Requester::kFusionLight) {
                event.sensorHandle = fusion_light_handle_;
                fusion_light_.completeFlush(std::move(event));
                continue;
            }
            output.push_back(std::move(event));
            continue;
        }

        // Forward every non-flush event unchanged.
        if (event.sensorType == kTypeUnderScreenRgbSensor && fusion_light_enabled_.load()) {
            fusion_light_.process(event, fusion_light_handle_);
        }
        output.push_back(std::move(event));
    }

    events = std::move(output);
}

void FusionLightPlugin::emitFusionEvent(Event event) {
    if (!fusion_light_enabled_.load() || host_ == nullptr) {
        return;
    }
    std::vector<Event> events;
    events.push_back(std::move(event));
    host_->emitEvents(std::move(events));
}

}  // namespace fusionlight

namespace oplus {

std::unique_ptr<Plugin> CreateFusionLightPlugin() {
    return std::make_unique<fusionlight::FusionLightPlugin>();
}

}  // namespace oplus
}  // namespace implementation
}  // namespace subhal
}  // namespace V2_1
}  // namespace sensors
}  // namespace hardware
}  // namespace android
