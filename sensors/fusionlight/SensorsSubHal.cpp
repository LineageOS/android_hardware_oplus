/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "SensorsSubHal.h"

#include <algorithm>
#include <utility>

#include <android-base/logging.h>
#include <hardware/sensors.h>

#include <SubHalHook.h>

using ::android::hardware::sensors::V1_0::MetaDataEventType;
using ::android::hardware::sensors::V1_0::SensorFlagBits;
using ::android::hardware::sensors::V2_1::implementation::ISensorsSubHal;

namespace android {
namespace hardware {
namespace sensors {
namespace V2_1 {
namespace subhal {
namespace implementation {
namespace fusionlight {
namespace {

#ifdef BACKEND_SUBHAL_LIB_NAME
constexpr auto kLibName = BACKEND_SUBHAL_LIB_NAME;
#else
constexpr auto kLibName = "sensors.qsh.so";
#endif

constexpr auto kTypeUnderScreenRgbSensor = static_cast<SensorType>(33171070);
constexpr auto kTypeMainFusionConfigSensor = static_cast<SensorType>(33171042);
constexpr int32_t kFusionLightHandle = 1;

SensorsSubHal* gSubHal = nullptr;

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

SensorsSubHal::SensorsSubHal()
    : fusion_light_([this](Event event) { emitFusionEvent(std::move(event)); }) {
    gSubHal = this;
    if (!hookTarget()) {
        LOG(ERROR) << "Failed to hook " << kLibName << ", FusionLight is unavailable";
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
    Return<Result> (ISensorsSubHal::*flush_pmf)(int32_t) = &ISensorsSubHal::flush;

    VtableHook hooks[] = {
            {"initialize", GetVtableSlot(initialize_pmf),
             reinterpret_cast<void*>(&SensorsSubHal::TargetInitialize),
             reinterpret_cast<void**>(&target_initialize_)},
            {"activate", GetVtableSlot(activate_pmf),
             reinterpret_cast<void*>(&SensorsSubHal::TargetActivate),
             reinterpret_cast<void**>(&target_activate_)},
            {"flush", GetVtableSlot(flush_pmf),
             reinterpret_cast<void*>(&SensorsSubHal::TargetFlush),
             reinterpret_cast<void**>(&target_flush_)},
    };
    if (!InstallVtableHooks(target_, hooks)) {
        target_ = nullptr;
        return false;
    }
    return true;
}

void SensorsSubHal::findSensors() {
    target_->getSensorsList_2_1([&](const auto& sensors) {
        const auto high_pwm = std::find_if(sensors.begin(), sensors.end(), [](const auto& sensor) {
            return sensor.type == kTypeUnderScreenRgbSensor;
        });
        if (high_pwm == sensors.end()) {
            LOG(ERROR) << kLibName << " has no high-PWM RGB sensor, FusionLight is unavailable";
            return;
        }

        const auto main_profile_sensor = std::find_if(
                sensors.begin(), sensors.end(),
                [](const auto& sensor) { return sensor.type == kTypeMainFusionConfigSensor; });
        const auto profile_sensor =
                main_profile_sensor == sensors.end() ? high_pwm : main_profile_sensor;

        high_pwm_handle_ = high_pwm->sensorHandle;
        fusion_light_info_ = *high_pwm;
        fusion_light_info_.sensorHandle = kFusionLightHandle;
        fusion_light_info_.name = "Oplus FusionLight Sensor";
        fusion_light_info_.type = SensorType::LIGHT;
        fusion_light_info_.typeAsString = "";
        fusion_light_info_.flags &= ~(static_cast<uint32_t>(SensorFlagBits::MASK_DIRECT_REPORT) |
                                      static_cast<uint32_t>(SensorFlagBits::MASK_DIRECT_CHANNEL));

        fusion_light_.initialize(profile_sensor->name.c_str());
        fusion_light_available_ = true;
        LOG(INFO) << "Added FusionLight sensor backed by high-PWM RGB sensor " << high_pwm_handle_;
    });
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
        std::lock_guard lock(sub_hal->control_mutex_);
        sub_hal->raw_enabled_ = false;
        sub_hal->fusion_light_enabled_.store(false);
        sub_hal->fusion_light_.setEnabled(false);
    }
    {
        std::lock_guard lock(sub_hal->flush_mutex_);
        sub_hal->pending_flushes_.clear();
    }
    return sub_hal->target_initialize_(self, new TargetCallback(sub_hal));
}

Return<Result> SensorsSubHal::TargetActivate(ISensorsSubHal* self, int32_t sensor_handle,
                                             bool enabled) {
    auto* sub_hal = gSubHal;
    if (!sub_hal->fusion_light_available_ || sensor_handle != sub_hal->high_pwm_handle_) {
        return sub_hal->target_activate_(self, sensor_handle, enabled);
    }
    return sub_hal->setEnabled(Requester::kRaw, enabled);
}

Return<Result> SensorsSubHal::TargetFlush(ISensorsSubHal* self, int32_t sensor_handle) {
    auto* sub_hal = gSubHal;
    if (!sub_hal->fusion_light_available_ || sensor_handle != sub_hal->high_pwm_handle_) {
        return sub_hal->target_flush_(self, sensor_handle);
    }
    return sub_hal->requestFlush(Requester::kRaw);
}

Return<Result> SensorsSubHal::setEnabled(Requester requester, bool enabled) {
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
        auto result = target_activate_(target_, high_pwm_handle_, should_be_physically_enabled);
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

Return<Result> SensorsSubHal::requestFlush(Requester requester) {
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

    auto result = target_flush_(target_, high_pwm_handle_);
    if (result != Result::OK) {
        std::lock_guard lock(flush_mutex_);
        if (!pending_flushes_.empty()) {
            pending_flushes_.pop_back();
        }
    }
    return result;
}

void SensorsSubHal::onTargetEvents(const std::vector<Event>& events, ScopedWakelock wakelock) {
    const auto callback = targetCallback();
    if (!fusion_light_available_) {
        callback->postEvents(events, std::move(wakelock));
        return;
    }

    std::vector<Event> output;
    output.reserve(events.size());

    for (const auto& event : events) {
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
                Event flush_event = event;
                flush_event.sensorHandle = kFusionLightHandle;
                fusion_light_.completeFlush(std::move(flush_event));
                continue;
            }
            output.push_back(event);
            continue;
        }

        // Forward every non-flush event unchanged.
        output.push_back(event);
        if (event.sensorType == kTypeUnderScreenRgbSensor && fusion_light_enabled_.load()) {
            fusion_light_.process(event, kFusionLightHandle);
        }
    }

    if (!output.empty()) {
        callback->postEvents(output, std::move(wakelock));
    }
}

void SensorsSubHal::emitFusionEvent(Event event) {
    const auto callback = fusionLightCallback();
    if (!fusion_light_enabled_.load() || callback == nullptr) {
        return;
    }
    std::vector<Event> events;
    events.push_back(std::move(event));
    callback->postEvents(events, callback->createScopedWakelock(false));
}

sp<IHalProxyCallback> SensorsSubHal::targetCallback() {
    std::lock_guard lock(callback_mutex_);
    return target_callback_;
}

sp<IHalProxyCallback> SensorsSubHal::fusionLightCallback() {
    std::lock_guard lock(callback_mutex_);
    return fusion_light_callback_;
}

Return<Result> SensorsSubHal::setOperationMode(OperationMode /* mode */) {
    // HalProxy reverts every sub-HAL if one rejects a mode, so accept them all.
    return Result::OK;
}

Return<Result> SensorsSubHal::activate(int32_t sensor_handle, bool enabled) {
    if (!fusion_light_available_ || sensor_handle != kFusionLightHandle) {
        return Result::BAD_VALUE;
    }
    return setEnabled(Requester::kFusionLight, enabled);
}

Return<Result> SensorsSubHal::batch(int32_t sensor_handle, int64_t sampling_period_ns,
                                    int64_t max_report_latency_ns) {
    if (!fusion_light_available_ || sensor_handle != kFusionLightHandle) {
        return Result::BAD_VALUE;
    }
    return target_->batch(high_pwm_handle_, sampling_period_ns, max_report_latency_ns);
}

Return<Result> SensorsSubHal::flush(int32_t sensor_handle) {
    if (!fusion_light_available_ || sensor_handle != kFusionLightHandle) {
        return Result::BAD_VALUE;
    }
    return requestFlush(Requester::kFusionLight);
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
    if (!fusion_light_available_) {
        callback({});
        return Void();
    }
    callback({fusion_light_info_});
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
    return "FusionLight-SubHal";
}

Return<Result> SensorsSubHal::initialize(const sp<IHalProxyCallback>& hal_proxy_callback) {
    {
        std::lock_guard lock(callback_mutex_);
        fusion_light_callback_ = hal_proxy_callback;
    }
    if (fusion_light_available_) {
        setEnabled(Requester::kFusionLight, false);
    }
    return Result::OK;
}

}  // namespace fusionlight
}  // namespace implementation
}  // namespace subhal
}  // namespace V2_1
}  // namespace sensors
}  // namespace hardware
}  // namespace android

ISensorsSubHal* sensorsHalGetSubHal_2_1(uint32_t* version) {
    static ::android::hardware::sensors::V2_1::subhal::implementation::fusionlight::SensorsSubHal
            sub_hal;
    *version = SUB_HAL_2_1_VERSION;
    return &sub_hal;
}
