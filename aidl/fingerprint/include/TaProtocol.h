/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "FpTypes.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <span>
#include <type_traits>

namespace android::fingerprint {

// Reverse-engineered, unverified against public vendor headers. Command IDs,
// selectors, results and layouts below preserve the working UFF implementation.
// They are a userspace/trustlet protocol, NOT definitions from fp_driver.h.
// Names describe observed use; they do not claim to be original vendor names.
// TaResult values are common results read from command response fields. Nested
// algorithm log returns and wrapper status values are a separate result layer.
// Values are meaningful only at the command stage where they are observed.
constexpr uint32_t kModuleFingerprint = 2;
constexpr uint32_t kModuleCalibrate = 5;

enum class TaCmd : uint32_t {
    Init = 2000,
    SetActiveGroup = 2002,
    GetFeature = 2003,
    Capture = 2004,
    PreEnroll = 2005,
    Enroll = 2006,
    EnrollTemperature = 2007,
    EnrollImage = 2008,
    EnrollSaveTemplate = 2009,
    PostEnroll = 2010,
    GetAuthenticatorId = 2011,
    Authenticate = 2012,
    AuthenticateStart = 2013,
    AuthCompare = 2014,
    AuthStudy = 2015,
    AuthFinish = 2016,
    RemoveFinger = 2017,
    Enumerate = 2018,
    Cancel = 2019,
    HmacKey = 2020,
    AuthStudyStep = 2048,
    SetBaseConfig = 2100,
    GetConfigField = 2101,
    EnrollFinish = 2102,
    TouchUpStatus = 2209,
    CalibrateWrite = 21,  // Calibration module, not the fingerprint module.
};

enum class TaResult : int32_t {
    Success = 0,
    EnrollTimeout = 268,
    CaptureReady = 5100,
    CaptureRetry = 5101,
    BrightnessUnstable = 5104,
    // Enrollment-image common results. The TA's nested algorithm log and outer
    // service wrapper may report different values for the same outcome.
    DuplicateSample = 5200,
    AlreadyEnrolled = 5201,
    EnrollmentError = 5202,
    NoMatch = 5300,
    NoMatchAlternate = 5301,
    Partial = 5302,
    Dirty = 5303,
    DirtyAlternate = 5304,
    TooFast = 5305,
    Private5308 = 5308,
    // Initialization results.
    CalibrationDataMissing = 5400,
    CalibrationDataCrcFail = 5401,
    CalibrationSensorIdMismatch = 5402,
    HardwareIdMismatch = 5403,
    HardwareBroken = 5404,
    AlgoInitFail = 5405,
    TooFastGuide = 5600,
    Private5601 = 5601,
    Private5602 = 5602,
    EnrollmentGuide = 5603,
    DirtyGuide = 5604,
    PartialGuide = 5605,
    Private5606 = 5606,
    PartialGuideAlternate = 5607,
    TooFastTransport = 10108,
    Retry = 10109,
    TaDead = 10110,
    RetryAlternate = 10115,
    NotLoaded = 10116,
};

constexpr int32_t kTaDead = static_cast<int32_t>(TaResult::TaDead);
constexpr int32_t kTaNeedRetry = static_cast<int32_t>(TaResult::Retry);
constexpr int32_t kTaNotLoaded = static_cast<int32_t>(TaResult::NotLoaded);
constexpr int32_t kTaEnrollTimeout = static_cast<int32_t>(TaResult::EnrollTimeout);

enum class TaConfigField : uint32_t {
    FpId = 10,
    IconSize = 11,
    IconLocation = 12,
    IconNumber = 13,
    SensorLocation = 14,
    SensorRotation = 15,
    SensorType = 16,
    CircleNumber = 17,
    StudySplitEnable = 28,
    CaptureSettleDelayMs = 42,
    TaLogBufLen = 49,
    ResetGpioLowWhenIdle = 80,
    HmacKeyDelay = 102,
    BrightnessStrategy = 1017,
};

namespace ta {

constexpr size_t kConfigStringSize = 32;
constexpr size_t kGroupPathSize = 128;
constexpr size_t kMaxEnrollments = 5;
constexpr uint32_t kCalibrationChunkSize = 1048576;  // 1 MiB.
constexpr size_t kCalibrationTrailerSize = 4;

// Explicit reserved regions retain every byte of the working wire layout.
// Packed tokens use the AOSP type; packet objects themselves remain aligned.
#pragma pack(push, 1)
struct Header {
    uint32_t module;
    TaCmd command;
    std::array<uint8_t, 8> reserved;
    uint64_t timestampMs;
    uint32_t commandLength;
    uint32_t extraLength;
};
static_assert(sizeof(Header) == 32);
static_assert(offsetof(Header, timestampMs) == 16);
static_assert(offsetof(Header, commandLength) == 24);
static_assert(offsetof(Header, extraLength) == 28);

// uff_spi uses module 0 and the requested image-table index as its command.
// -1 lists candidates; a subsequent index probes one of multiple candidates.
// Both public V2/V3 services use this 408-byte packet and six-entry reply.
struct DiscoveryReply {
    int32_t count;
    std::array<int32_t, 6> imageIndices;
    std::array<std::array<char, kConfigStringSize>, 6> sensorIds;
};
struct alignas(8) DiscoveryCommand {
    Header header;
    std::array<uint8_t, 156> reserved;
    DiscoveryReply reply;
};
static_assert(sizeof(DiscoveryReply) == 220);
static_assert(sizeof(DiscoveryCommand) == 408);
static_assert(offsetof(DiscoveryCommand, reply) == 188);
static_assert(offsetof(DiscoveryReply, imageIndices) == 4);
static_assert(offsetof(DiscoveryReply, sensorIds) == 28);

struct alignas(8) InitCommand {
    static constexpr TaCmd kCommand = TaCmd::Init;
    Header header;
    std::array<uint8_t, 188> reservedBeforeState;
    uint32_t calibrationState;
    std::array<uint8_t, 224> reservedTail;
};
static_assert(sizeof(InitCommand) == 448);
static_assert(offsetof(InitCommand, calibrationState) == 220);

struct alignas(8) ActiveGroupCommand {
    static constexpr TaCmd kCommand = TaCmd::SetActiveGroup;
    Header header;
    std::array<uint8_t, 16> reserved;
    uint32_t groupId;
    std::array<char, kGroupPathSize> path;
    std::array<uint8_t, 76> reservedTail;
};
static_assert(sizeof(ActiveGroupCommand) == 256);
static_assert(offsetof(ActiveGroupCommand, groupId) == 48);
static_assert(offsetof(ActiveGroupCommand, path) == 52);

struct alignas(8) PreEnrollCommand {
    static constexpr TaCmd kCommand = TaCmd::PreEnroll;
    Header header;
    std::array<uint8_t, 88> reserved;
    uint64_t challenge;
};
static_assert(sizeof(PreEnrollCommand) == 128);
static_assert(offsetof(PreEnrollCommand, challenge) == 120);

struct alignas(8) PostEnrollCommand {
    static constexpr TaCmd kCommand = TaCmd::PostEnroll;
    Header header;
    std::array<uint8_t, 88> reserved;
};
static_assert(sizeof(PostEnrollCommand) == 120);

struct alignas(8) EnrollCommand {
    static constexpr TaCmd kCommand = TaCmd::Enroll;
    Header header;
    std::array<uint8_t, 16> reserved;
    uint32_t groupId;
    uint8_t reservedBeforeToken;
    hw_auth_token_t authToken;
    std::array<uint8_t, 2> reservedBeforeTimeout;
    uint32_t timeoutSeconds;
    std::array<uint8_t, 32> reservedBeforeResult;
    int32_t result;
    std::array<uint8_t, 36> reservedTail;
};
static_assert(sizeof(EnrollCommand) == 200);
static_assert(offsetof(EnrollCommand, groupId) == 48);
static_assert(offsetof(EnrollCommand, authToken) == 53);
static_assert(offsetof(EnrollCommand, timeoutSeconds) == 124);
static_assert(offsetof(EnrollCommand, result) == 160);

struct alignas(8) EnrollTemperatureCommand {
    static constexpr TaCmd kCommand = TaCmd::EnrollTemperature;
    Header header;
    std::array<uint8_t, 36> reserved;
    int32_t temperature;
    std::array<uint8_t, 72> reservedTail;
};
static_assert(sizeof(EnrollTemperatureCommand) == 144);
static_assert(offsetof(EnrollTemperatureCommand, temperature) == 68);

struct alignas(8) EnrollImageCommand {
    static constexpr TaCmd kCommand = TaCmd::EnrollImage;
    Header header;
    std::array<uint8_t, 52> reservedBeforeResult;
    int32_t result;
    std::array<uint8_t, 44> reservedBeforeId;
    uint32_t fingerId;
    std::array<uint8_t, 4> reservedBeforeRemaining;
    int32_t remaining;
    std::array<uint8_t, 32> reservedTail;
};
static_assert(sizeof(EnrollImageCommand) == 176);
static_assert(offsetof(EnrollImageCommand, result) == 84);
static_assert(offsetof(EnrollImageCommand, fingerId) == 132);
static_assert(offsetof(EnrollImageCommand, remaining) == 140);

struct alignas(8) SaveTemplateCommand {
    static constexpr TaCmd kCommand = TaCmd::EnrollSaveTemplate;
    Header header;
    std::array<uint8_t, 96> reserved;
};
static_assert(sizeof(SaveTemplateCommand) == 128);

struct alignas(8) EnrollFinishCommand {
    static constexpr TaCmd kCommand = TaCmd::EnrollFinish;
    Header header;
    std::array<uint8_t, 16> reserved;
};
static_assert(sizeof(EnrollFinishCommand) == 48);

struct alignas(8) AuthenticatorIdCommand {
    static constexpr TaCmd kCommand = TaCmd::GetAuthenticatorId;
    Header header;
    std::array<uint8_t, 88> reserved;
    uint64_t authenticatorId;
};
static_assert(sizeof(AuthenticatorIdCommand) == 128);
static_assert(offsetof(AuthenticatorIdCommand, authenticatorId) == 120);

struct alignas(8) FeatureCommand {
    static constexpr TaCmd kCommand = TaCmd::GetFeature;
    Header header;
    std::array<uint8_t, 16> reserved;
    uint32_t retryIndex;
    WorkMode mode;
    std::array<uint8_t, 32> reservedBeforeResult;
    int32_t result;
    std::array<uint8_t, 68> reservedTail;
};
static_assert(sizeof(FeatureCommand) == 160);
static_assert(offsetof(FeatureCommand, retryIndex) == 48);
static_assert(offsetof(FeatureCommand, mode) == 52);
static_assert(offsetof(FeatureCommand, result) == 88);

struct CaptureResponse {
    int32_t result;
    int32_t value;
    std::array<uint8_t, 32> reserved;
    uint8_t ignoreTooFast;
    uint8_t needTouchUp;
    std::array<uint8_t, 22> reservedTail;
};
static_assert(sizeof(CaptureResponse) == 64);

struct alignas(8) CaptureCommand {
    static constexpr TaCmd kCommand = TaCmd::Capture;
    Header header;
    std::array<uint8_t, 16> reserved;
    uint32_t retryIndex;
    WorkMode mode;
    uint32_t screenState;
    std::array<uint8_t, 16> reservedBeforeDate;
    uint32_t date;
    std::array<uint8_t, 28> reservedBeforeResponse;
    CaptureResponse response;
    std::array<uint8_t, 12> reservedTail;
};
static_assert(sizeof(CaptureCommand) == 184);
static_assert(offsetof(CaptureCommand, retryIndex) == 48);
static_assert(offsetof(CaptureCommand, mode) == 52);
static_assert(offsetof(CaptureCommand, screenState) == 56);
static_assert(offsetof(CaptureCommand, date) == 76);
static_assert(offsetof(CaptureCommand, response) == 108);
static_assert(offsetof(CaptureCommand, response) + offsetof(CaptureResponse, value) == 112);
static_assert(offsetof(CaptureCommand, response) + offsetof(CaptureResponse, ignoreTooFast) == 148);
static_assert(offsetof(CaptureCommand, response) + offsetof(CaptureResponse, needTouchUp) == 149);

struct alignas(8) TouchUpCommand {
    static constexpr TaCmd kCommand = TaCmd::TouchUpStatus;
    Header header;
    std::array<uint8_t, 76> reservedBeforeStatus;
    uint8_t fingerUpPending;
    std::array<uint8_t, 160> reservedBeforeRetry;
    uint8_t retry;
    std::array<uint8_t, 122> reservedTail;
};
static_assert(sizeof(TouchUpCommand) == 392);
static_assert(offsetof(TouchUpCommand, fingerUpPending) == 108);
static_assert(offsetof(TouchUpCommand, retry) == 269);

struct alignas(8) AuthenticateCommand {
    static constexpr TaCmd kCommand = TaCmd::Authenticate;
    Header header;
    std::array<uint8_t, 16> reserved;
    uint32_t groupId;
    std::array<uint8_t, 4> reservedBeforeOperation;
    uint64_t operationId;
    uint32_t scenario;
    std::array<uint8_t, 68> reservedTail;
};
static_assert(sizeof(AuthenticateCommand) == 136);
static_assert(offsetof(AuthenticateCommand, groupId) == 48);
static_assert(offsetof(AuthenticateCommand, operationId) == 56);
static_assert(offsetof(AuthenticateCommand, scenario) == 64);

struct alignas(8) AuthStartCommand {
    static constexpr TaCmd kCommand = TaCmd::AuthenticateStart;
    Header header;
    std::array<uint8_t, 36> reserved;
    uint32_t startFlag;
    int32_t temperature;
    std::array<uint8_t, 12> reservedBeforeBrightness;
    uint32_t brightness;
    std::array<uint8_t, 68> reservedTail;
};
static_assert(sizeof(AuthStartCommand) == 160);
static_assert(offsetof(AuthStartCommand, startFlag) == 68);
static_assert(offsetof(AuthStartCommand, temperature) == 72);
static_assert(offsetof(AuthStartCommand, brightness) == 88);

struct alignas(8) AuthCompareCommand {
    static constexpr TaCmd kCommand = TaCmd::AuthCompare;
    Header header;
    std::array<uint8_t, 16> reserved;
    uint32_t retryIndex;
    std::array<uint8_t, 32> reservedBeforeResult;
    int32_t result;
    std::array<uint8_t, 36> reservedBeforeStudy;
    uint32_t studyRequested;
    int32_t fingerId;
    std::array<uint8_t, 4> reservedBeforeToken;
    hw_auth_token_t authToken;
    std::array<uint8_t, 35> reservedTail;
};
static_assert(sizeof(AuthCompareCommand) == 240);
static_assert(offsetof(AuthCompareCommand, retryIndex) == 48);
static_assert(offsetof(AuthCompareCommand, result) == 84);
static_assert(offsetof(AuthCompareCommand, studyRequested) == 124);
static_assert(offsetof(AuthCompareCommand, fingerId) == 128);
static_assert(offsetof(AuthCompareCommand, authToken) == 136);

struct alignas(8) AuthStudyCommand {
    static constexpr TaCmd kCommand = TaCmd::AuthStudy;
    Header header;
    std::array<uint8_t, 48> reserved;
    uint32_t fingerId;
    std::array<uint8_t, 44> reservedTail;
};
static_assert(sizeof(AuthStudyCommand) == 128);
static_assert(offsetof(AuthStudyCommand, fingerId) == 80);

enum class StudyAction : int32_t { Complete = -1, Yield = 13 };
struct alignas(4) StudyState {
    std::array<uint8_t, 4> reserved;
    StudyAction action;
    std::array<uint8_t, 128> opaqueBeforeResult;
    uint32_t callbackResult;
    std::array<uint8_t, 10372> opaqueTail;
};
static_assert(sizeof(StudyState) == 10512);
static_assert(offsetof(StudyState, action) == 4);
static_assert(offsetof(StudyState, callbackResult) == 136);

struct alignas(8) AuthStudyStepCommand {
    static constexpr TaCmd kCommand = TaCmd::AuthStudyStep;
    Header header;
    std::array<uint8_t, 48> reserved;
    uint32_t fingerId;
    StudyState state;
    std::array<uint8_t, 4> reservedTail;
};
static_assert(sizeof(AuthStudyStepCommand) == 10600);
static_assert(offsetof(AuthStudyStepCommand, fingerId) == 80);
static_assert(offsetof(AuthStudyStepCommand, state) == 84);

struct alignas(8) AuthFinishCommand {
    static constexpr TaCmd kCommand = TaCmd::AuthFinish;
    Header header;
    std::array<uint8_t, 88> reserved;
};
static_assert(sizeof(AuthFinishCommand) == 120);

struct alignas(8) EnumerateCommand {
    static constexpr TaCmd kCommand = TaCmd::Enumerate;
    Header header;
    std::array<uint8_t, 96> reserved;
    uint32_t count;
    std::array<uint32_t, kMaxEnrollments> fingerIds;
};
static_assert(sizeof(EnumerateCommand) == 152);
static_assert(offsetof(EnumerateCommand, count) == 128);
static_assert(offsetof(EnumerateCommand, fingerIds) == 132);

struct alignas(8) RemoveFingerCommand {
    static constexpr TaCmd kCommand = TaCmd::RemoveFinger;
    Header header;
    std::array<uint8_t, 16> reserved;
    uint32_t groupId;
    uint32_t fingerId;
    std::array<uint8_t, 72> reservedTail;
};
static_assert(sizeof(RemoveFingerCommand) == 128);
static_assert(offsetof(RemoveFingerCommand, groupId) == 48);
static_assert(offsetof(RemoveFingerCommand, fingerId) == 52);

struct alignas(8) CancelCommand {
    static constexpr TaCmd kCommand = TaCmd::Cancel;
    Header header;
    std::array<uint8_t, 16> reserved;
};
static_assert(sizeof(CancelCommand) == 48);

// Variable payload follows this prefix; four reserved trailer bytes follow it.
struct CalibrationPrefix {
    static constexpr TaCmd kCommand = TaCmd::CalibrateWrite;
    Header header;
    uint32_t totalSize;
    uint32_t offset;
    std::array<uint8_t, 8> reserved;
    uint32_t chunkSize;
};
static_assert(sizeof(CalibrationPrefix) == 52);
static_assert(offsetof(CalibrationPrefix, totalSize) == 32);
static_assert(offsetof(CalibrationPrefix, offset) == 36);
static_assert(offsetof(CalibrationPrefix, chunkSize) == 48);

struct alignas(8) BaseConfigCommand {
    static constexpr TaCmd kCommand = TaCmd::SetBaseConfig;
    Header header;
    uint8_t state;
    std::array<uint8_t, 15> reserved;
    std::array<char, kConfigStringSize> project;
    std::array<char, kConfigStringSize> lcd;
    std::array<char, kConfigStringSize> sensorId;
    std::array<char, kConfigStringSize> lockState;
};
static_assert(sizeof(BaseConfigCommand) == 176);
static_assert(offsetof(BaseConfigCommand, project) == 48);
static_assert(offsetof(BaseConfigCommand, lcd) == 80);
static_assert(offsetof(BaseConfigCommand, sensorId) == 112);
static_assert(offsetof(BaseConfigCommand, lockState) == 144);

struct alignas(8) ConfigFieldCommand {
    static constexpr TaCmd kCommand = TaCmd::GetConfigField;
    Header header;
    std::array<uint8_t, 16> reserved;
    TaConfigField selector;
    std::array<uint8_t, 4> reservedBeforeValue;
    std::array<uint8_t, 512> value;
    uint32_t requestedLength;
    std::array<uint8_t, 4> reservedTail;
};
static_assert(sizeof(ConfigFieldCommand) == 576);
static_assert(offsetof(ConfigFieldCommand, selector) == 48);
static_assert(offsetof(ConfigFieldCommand, value) == 56);
static_assert(offsetof(ConfigFieldCommand, requestedLength) == 568);

// Reverse-engineered, unverified keymaster subprotocol and QSEE shared
// envelope.
struct KeymasterHmacRequest {
    uint32_t command = 517;
    uint32_t subcommand = 2;
};
struct KeymasterHmacResponse {
    uint32_t status;
    uint32_t keyOffset;
    uint32_t keyLength;
    std::array<uint8_t, 244> payload;
};
static_assert(sizeof(KeymasterHmacRequest) == 8);
static_assert(sizeof(KeymasterHmacResponse) == 256);
static_assert(offsetof(KeymasterHmacResponse, keyOffset) == 4);
static_assert(offsetof(KeymasterHmacResponse, keyLength) == 8);

struct alignas(8) HmacKeyCommand {
    static constexpr TaCmd kCommand = TaCmd::HmacKey;
    Header header;
    std::array<uint8_t, 16> reserved;
    KeymasterHmacResponse response;
};
static_assert(sizeof(HmacKeyCommand) == 304);
static_assert(offsetof(HmacKeyCommand, response) == 48);

struct SharedEnvelope {
    uint32_t payloadSize;
    std::array<uint8_t, 12> dmaAddressSlot;
    uint32_t status;
    std::array<uint8_t, 44> reserved;
};
static_assert(sizeof(SharedEnvelope) == 64);
static_assert(offsetof(SharedEnvelope, dmaAddressSlot) == 4);
static_assert(offsetof(SharedEnvelope, status) == 16);
#pragma pack(pop)

template <typename T>
T command(uint32_t module = kModuleFingerprint) {
    static_assert(std::is_trivially_copyable_v<T> && std::is_standard_layout_v<T>);
    T request = {};
    request.header.module = module;
    request.header.command = T::kCommand;
    return request;
}

template <typename T>
std::span<uint8_t> bytes(T& object) {
    static_assert(std::is_trivially_copyable_v<T>);
    return {reinterpret_cast<uint8_t*>(&object), sizeof(object)};
}

// The wire uses the raw tm year (since 1900) and zero-based month.
inline uint32_t packCaptureDate(const std::tm& time) {
    return (static_cast<uint32_t>(time.tm_year) << 16) | (static_cast<uint32_t>(time.tm_mon) << 8) |
           static_cast<uint32_t>(time.tm_mday);
}

inline uint64_t millisecondsSinceLocalMidnight(const std::tm& time, long microseconds) {
    const int64_t seconds = time.tm_hour * 3600LL + time.tm_min * 60LL + time.tm_sec;
    return static_cast<uint64_t>((seconds * 1000000LL + microseconds) / 1000);
}

}  // namespace ta
}  // namespace android::fingerprint
