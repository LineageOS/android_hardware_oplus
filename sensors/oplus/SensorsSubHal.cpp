/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "SensorsSubHal.h"

#include <dlfcn.h>

#include <algorithm>
#include <utility>

#include <android-base/logging.h>

using ::android::hardware::sensors::V2_1::implementation::ISensorsSubHal;

namespace android {
namespace hardware {
namespace sensors {
namespace V2_1 {
namespace subhal {
namespace implementation {
namespace oplus {
namespace {

#ifdef BACKEND_SUBHAL_LIB_NAME
constexpr auto kLibName = BACKEND_SUBHAL_LIB_NAME;
#else
constexpr auto kLibName = "sensors.qsh.so";
#endif

constexpr int32_t kVirtualSensorHandleBase = 0x10000;

// Plugins are shared libraries, enabled through soong config. They run in this order.
std::vector<std::unique_ptr<Plugin>> CreatePlugins() {
    std::vector<std::unique_ptr<Plugin>> plugins;
#ifdef ENABLE_FUSIONLIGHT
    plugins.push_back(CreateFusionLightPlugin());
#endif
#ifdef ENABLE_STEPKEEPALIVE
    plugins.push_back(CreateStepKeepalivePlugin());
#endif
    return plugins;
}

}  // anonymous namespace

Result SensorsSubHal::BackendControl::activate(int32_t sensor_handle, bool enabled) {
    return backend_->activate(sensor_handle, enabled);
}

Result SensorsSubHal::BackendControl::batch(int32_t sensor_handle, int64_t sampling_period_ns,
                                            int64_t max_report_latency_ns) {
    return backend_->batch(sensor_handle, sampling_period_ns, max_report_latency_ns);
}

Result SensorsSubHal::BackendControl::flush(int32_t sensor_handle) {
    return backend_->flush(sensor_handle);
}

SensorsSubHal::SensorsSubHal() {
    void* handle = dlopen(kLibName, RTLD_NOW);
    if (handle == nullptr) {
        LOG(FATAL) << "dlopen " << kLibName << " failed: " << dlerror();
    }

    const auto get_sub_hal = reinterpret_cast<ISensorsSubHal* (*)(uint32_t*)>(
            dlsym(handle, "sensorsHalGetSubHal_2_1"));
    if (get_sub_hal == nullptr) {
        LOG(FATAL) << "sensorsHalGetSubHal_2_1 is missing from " << kLibName;
    }

    uint32_t version = 0;
    backend_ = get_sub_hal(&version);
    if (backend_ == nullptr || version != SUB_HAL_2_1_VERSION) {
        LOG(FATAL) << kLibName << " returned sub-HAL " << backend_ << " version " << std::hex
                   << version;
    }

    backend_control_ = std::make_unique<BackendControl>(backend_);
    head_ = backend_control_.get();
    loadPlugins();
}

void SensorsSubHal::loadPlugins() {
    std::vector<SensorInfo> sensors;
    backend_->getSensorsList_2_1(
            [&](const auto& list) { sensors.assign(list.begin(), list.end()); });
    for (const auto& sensor : sensors) {
        backend_handles_.insert(sensor.sensorHandle);
    }

    auto candidates = CreatePlugins();

    // Chain plugins in reverse, so that the first one receives requests first.
    for (auto it = candidates.rbegin(); it != candidates.rend(); ++it) {
        auto& plugin = *it;
        plugin->setNext(head_);
        if (!plugin->probe(sensors, *this)) {
            LOG(INFO) << "Plugin " << plugin->getName() << " is not applicable";
            continue;
        }
        LOG(INFO) << "Loaded plugin " << plugin->getName();
        head_ = plugin.get();
        plugins_.insert(plugins_.begin(), std::move(plugin));
    }
}

bool SensorsSubHal::isVirtualSensor(int32_t sensor_handle) const {
    return std::any_of(virtual_sensors_.begin(), virtual_sensors_.end(),
                       [&](const auto& sensor) { return sensor.sensorHandle == sensor_handle; });
}

sp<IHalProxyCallback> SensorsSubHal::halProxyCallback() {
    std::lock_guard lock(callback_mutex_);
    return hal_proxy_callback_;
}

int32_t SensorsSubHal::addSensor(SensorInfo info) {
    int32_t sensor_handle =
            kVirtualSensorHandleBase + static_cast<int32_t>(virtual_sensors_.size());
    while (backend_handles_.count(sensor_handle) != 0 || isVirtualSensor(sensor_handle)) {
        sensor_handle++;
    }
    info.sensorHandle = sensor_handle;
    LOG(INFO) << "Added virtual sensor " << sensor_handle << " (" << info.name << ")";
    virtual_sensors_.push_back(std::move(info));
    return sensor_handle;
}

void SensorsSubHal::emitEvents(std::vector<Event> events) {
    const auto callback = halProxyCallback();
    if (callback == nullptr || events.empty()) {
        return;
    }
    callback->postEvents(events, callback->createScopedWakelock(false));
}

Return<Result> SensorsSubHal::setOperationMode(OperationMode mode) {
    return backend_->setOperationMode(mode);
}

Return<Result> SensorsSubHal::activate(int32_t sensor_handle, bool enabled) {
    return head_->activate(sensor_handle, enabled);
}

Return<Result> SensorsSubHal::batch(int32_t sensor_handle, int64_t sampling_period_ns,
                                    int64_t max_report_latency_ns) {
    return head_->batch(sensor_handle, sampling_period_ns, max_report_latency_ns);
}

Return<Result> SensorsSubHal::flush(int32_t sensor_handle) {
    return head_->flush(sensor_handle);
}

Return<void> SensorsSubHal::registerDirectChannel(const SharedMemInfo& mem,
                                                  ISensors::registerDirectChannel_cb callback) {
    return backend_->registerDirectChannel(mem, callback);
}

Return<Result> SensorsSubHal::unregisterDirectChannel(int32_t channel_handle) {
    return backend_->unregisterDirectChannel(channel_handle);
}

Return<void> SensorsSubHal::configDirectReport(int32_t sensor_handle, int32_t channel_handle,
                                               RateLevel rate,
                                               ISensors::configDirectReport_cb callback) {
    if (isVirtualSensor(sensor_handle)) {
        callback(Result::BAD_VALUE, 0);
        return Void();
    }
    return backend_->configDirectReport(sensor_handle, channel_handle, rate, callback);
}

Return<void> SensorsSubHal::getSensorsList_2_1(ISensors::getSensorsList_2_1_cb callback) {
    return backend_->getSensorsList_2_1([&](const auto& source) {
        if (virtual_sensors_.empty()) {
            callback(source);
            return;
        }
        hidl_vec<SensorInfo> sensors(source.size() + virtual_sensors_.size());
        auto it = std::copy(source.begin(), source.end(), sensors.begin());
        std::copy(virtual_sensors_.begin(), virtual_sensors_.end(), it);
        callback(sensors);
    });
}

Return<Result> SensorsSubHal::injectSensorData_2_1(const Event& event) {
    if (isVirtualSensor(event.sensorHandle)) {
        return Result::BAD_VALUE;
    }
    return backend_->injectSensorData_2_1(event);
}

Return<void> SensorsSubHal::debug(const hidl_handle& fd, const hidl_vec<hidl_string>& args) {
    return backend_->debug(fd, args);
}

const std::string SensorsSubHal::getName() {
    return backend_->getName();
}

Return<Result> SensorsSubHal::initialize(const sp<IHalProxyCallback>& hal_proxy_callback) {
    {
        std::lock_guard lock(callback_mutex_);
        hal_proxy_callback_ = hal_proxy_callback;
    }
    for (const auto& plugin : plugins_) {
        plugin->reset();
    }
    return backend_->initialize(this);
}

Return<void> SensorsSubHal::onDynamicSensorsConnected(
        const hidl_vec<V1_0::SensorInfo>& sensor_infos) {
    return halProxyCallback()->onDynamicSensorsConnected(sensor_infos);
}

Return<void> SensorsSubHal::onDynamicSensorsDisconnected(const hidl_vec<int32_t>& sensor_handles) {
    return halProxyCallback()->onDynamicSensorsDisconnected(sensor_handles);
}

Return<void> SensorsSubHal::onDynamicSensorsConnected_2_1(
        const hidl_vec<V2_1::SensorInfo>& sensor_infos) {
    return halProxyCallback()->onDynamicSensorsConnected_2_1(sensor_infos);
}

void SensorsSubHal::postEvents(const std::vector<Event>& events, ScopedWakelock wakelock) {
    const auto callback = halProxyCallback();
    if (plugins_.empty()) {
        callback->postEvents(events, std::move(wakelock));
        return;
    }

    std::vector<Event> output = events;
    for (auto it = plugins_.rbegin(); it != plugins_.rend(); ++it) {
        (*it)->onEvents(output);
    }
    if (!output.empty()) {
        callback->postEvents(output, std::move(wakelock));
    }
}

ScopedWakelock SensorsSubHal::createScopedWakelock(bool lock) {
    return halProxyCallback()->createScopedWakelock(lock);
}

}  // namespace oplus
}  // namespace implementation
}  // namespace subhal
}  // namespace V2_1
}  // namespace sensors
}  // namespace hardware
}  // namespace android

ISensorsSubHal* sensorsHalGetSubHal_2_1(uint32_t* version) {
    static ::android::hardware::sensors::V2_1::subhal::implementation::oplus::SensorsSubHal sub_hal;
    *version = SUB_HAL_2_1_VERSION;
    return &sub_hal;
}
