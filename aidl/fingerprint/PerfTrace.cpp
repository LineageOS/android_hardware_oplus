/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "OplusFingerprintPerf"

#include "PerfTrace.h"

#include <android-base/logging.h>

#include <cstring>

namespace android {
namespace fingerprint {

namespace {
const char* sourceName(TouchSource source) {
    switch (source) {
        case TouchSource::Kernel:
            return "kernel";
        case TouchSource::Pointer:
            return "pointer";
    }
    return "unknown";
}
}  // namespace

/*
 * adb shell setprop log.tag.OplusFingerprintPerf VERBOSE
 * Per-press timing starts on the next touch. Set the tag to INFO to disable
 * tracing without restarting the HAL.
 */
PerfTrace::Clock::time_point PerfTrace::startTime() {
    return WOULD_LOG(VERBOSE) ? Clock::now() : Clock::time_point{};
}

PerfTrace::Post PerfTrace::notePost(Source source, bool accepted) {
    Post post;
    if (accepted && WOULD_LOG(VERBOSE)) {
        post = {source,
                Clock::now(),
                {mKernelPosts.load(), mPointerPosts.load(), mKernelAccepted.load(),
                 mPointerAccepted.load(), mDropped.load()}};
    }
    switch (source) {
        case Source::Kernel:
            mKernelPosts.fetch_add(1, std::memory_order_relaxed);
            if (accepted) {
                mKernelAccepted.fetch_add(1, std::memory_order_relaxed);
            }
            break;
        case Source::Pointer:
            mPointerPosts.fetch_add(1, std::memory_order_relaxed);
            if (accepted) {
                mPointerAccepted.fetch_add(1, std::memory_order_relaxed);
            }
            break;
    }
    if (!accepted) {
        mDropped.fetch_add(1, std::memory_order_relaxed);
    }
    return post;
}

std::string PerfTrace::describeCounters() const {
    return "input_kernel_posts=" + std::to_string(mKernelPosts.load(std::memory_order_relaxed)) +
           " input_kernel_accepted=" +
           std::to_string(mKernelAccepted.load(std::memory_order_relaxed)) +
           " input_pointer_posts=" + std::to_string(mPointerPosts.load(std::memory_order_relaxed)) +
           " input_pointer_accepted=" +
           std::to_string(mPointerAccepted.load(std::memory_order_relaxed)) +
           " input_dropped=" + std::to_string(mDropped.load(std::memory_order_relaxed));
}

void PerfTrace::begin(const Post& post, uint64_t operation, uint64_t contact) {
    if (post.postedAt == Clock::time_point{}) {
        mActive.store(false, std::memory_order_relaxed);
        return;
    }

    std::lock_guard<std::mutex> lock(mMutex);
    mStages.clear();
    mTa.clear();
    mSource = post.source;
    mResultQueuedUs = 0;
    mOperation = operation;
    mContact = contact;
    mStart = post.postedAt;
    mLast = mStart;
    mBefore = post.before;
    mActive.store(true, std::memory_order_relaxed);
}

void PerfTrace::mark(const char* stage) {
    if (!mActive.load(std::memory_order_relaxed)) {
        return;
    }

    std::lock_guard<std::mutex> lock(mMutex);
    if (!mActive.load(std::memory_order_relaxed)) {
        return;
    }
    const Clock::time_point now = Clock::now();
    const uint64_t durationUs = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(now - mLast).count());
    if (std::strcmp(stage, "result_queued") == 0) {
        // Local result-handling endpoint, not a first-visible-frame clock.
        // Callback delivery can already overlap synchronous local notification.
        mResultQueuedUs = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(now - mStart).count());
    }
    mStages.push_back({stage, durationUs});
    mLast = now;
}

void PerfTrace::recordTa(uint32_t command, uint64_t durationUs) {
    if (!mActive.load(std::memory_order_relaxed)) {
        return;
    }
    std::lock_guard<std::mutex> lock(mMutex);
    if (!mActive.load(std::memory_order_relaxed)) {
        return;
    }
    mTa.push_back({command, durationUs});
}

void PerfTrace::recordSetup(const char* stage, Clock::time_point start) {
    if (start == Clock::time_point{}) return;
    const auto durationUs = elapsedUs(start);
    std::lock_guard<std::mutex> lock(mMutex);
    for (auto& entry : mSetup) {
        if (entry.first == stage) {
            entry.second = durationUs;
            return;
        }
    }
    mSetup.emplace_back(stage, durationUs);
}

void PerfTrace::clearSetup() {
    std::lock_guard<std::mutex> lock(mMutex);
    mSetup.clear();
}

void PerfTrace::finish(int result) {
    if (!mActive.load(std::memory_order_relaxed)) {
        return;
    }

    std::lock_guard<std::mutex> lock(mMutex);
    if (!mActive.load(std::memory_order_relaxed)) {
        return;
    }

    const uint64_t totalUs = elapsedUs(mStart);
    const uint64_t kernelPosts = mKernelPosts.load(std::memory_order_relaxed) - mBefore.kernelPosts;
    const uint64_t pointerPosts =
            mPointerPosts.load(std::memory_order_relaxed) - mBefore.pointerPosts;
    const uint64_t kernelAccepted =
            mKernelAccepted.load(std::memory_order_relaxed) - mBefore.kernelAccepted;
    const uint64_t pointerAccepted =
            mPointerAccepted.load(std::memory_order_relaxed) - mBefore.pointerAccepted;
    const uint64_t dropped = mDropped.load(std::memory_order_relaxed) - mBefore.dropped;

    std::string line = "Perf: src=";
    line += sourceName(mSource);
    line += " op=" + std::to_string(mOperation) + " contact=" + std::to_string(mContact);
    line += " total_us=" + std::to_string(totalUs);
    line += " result_queued_us=" + std::to_string(mResultQueuedUs);
    line += " result=" + std::to_string(result);
    line += " posts=kernel=" + std::to_string(kernelPosts) + "/" + std::to_string(kernelAccepted);
    line += " pointer=" + std::to_string(pointerPosts) + "/" + std::to_string(pointerAccepted);
    line += " dropped=" + std::to_string(dropped);

    for (const auto& entry : mSetup) {
        line += " setup_" + entry.first + "=" + std::to_string(entry.second);
    }

    line += " stages=";
    if (mStages.empty()) {
        line += "none";
    } else {
        bool first = true;
        for (const auto& stage : mStages) {
            if (!first) {
                line += ",";
            }
            first = false;
            line += stage.name + "=" + std::to_string(stage.durationUs);
        }
    }

    line += " ta=";
    if (mTa.empty()) {
        line += "none";
    } else {
        bool first = true;
        for (const auto& entry : mTa) {
            if (!first) {
                line += ",";
            }
            first = false;
            line += std::to_string(entry.command) + ":" + std::to_string(entry.durationUs);
        }
    }

    LOG(VERBOSE) << line;
    mActive.store(false, std::memory_order_relaxed);
}

}  // namespace fingerprint
}  // namespace android
