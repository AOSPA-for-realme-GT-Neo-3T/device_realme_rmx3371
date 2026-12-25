/*
 * Copyright (C) 2026 bibindasb
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "Booster.h"

#include <algorithm>
#include <string>

#include <android-base/file.h>
#include <android-base/logging.h>

namespace aidl::android::hardware::power::impl::example {

using namespace std::chrono_literals;

namespace {

/* uclamp.min in percent of the fastest core. The small cores reach 25, the big ones 76. */
constexpr int kInteraction = 50;
constexpr int kLaunch = 80;

/* Android gives a duration for flings only. The finger may rest before it moves again. */
constexpr auto kInteractionDefault = 600ms;
constexpr auto kInteractionMax = 4000ms;
constexpr auto kFrameAfterPause = 100ms;
/* In case the end of a start never comes */
constexpr auto kLaunchMax = 4000ms;

constexpr const char* kNodes[] = {
        "/dev/cpuctl/top-app/cpu.uclamp.min",
        "/dev/cpuctl/foreground/cpu.uclamp.min",
};

void setMinimum(int percent) {
    for (const char* node : kNodes) {
        if (!::android::base::WriteStringToFile(std::to_string(percent), node))
            PLOG(ERROR) << "write " << percent << " to " << node;
    }
}

}  // namespace

Booster::Booster() : mThread(&Booster::run, this) {}

void Booster::extend(Clock::time_point& until, std::chrono::milliseconds duration) {
    const auto end = Clock::now() + duration;
    std::lock_guard<std::mutex> lock(mLock);
    if (!mScreenOn || end <= until) return;
    until = end;
    mChanged.notify_one();
}

void Booster::interaction(std::chrono::milliseconds duration) {
    /* A fling still needs the time after its last hint */
    extend(mInteractionUntil,
           std::min(std::max(duration, std::chrono::milliseconds(kInteractionDefault)),
                    std::chrono::milliseconds(kInteractionMax)));
}

void Booster::frameAfterPause() {
    extend(mInteractionUntil, kFrameAfterPause);
}

void Booster::launch(bool on) {
    if (on) {
        extend(mLaunchUntil, kLaunchMax);
        return;
    }
    std::lock_guard<std::mutex> lock(mLock);
    mLaunchUntil = {};
    mChanged.notify_one();
}

void Booster::screen(bool on) {
    std::lock_guard<std::mutex> lock(mLock);
    mScreenOn = on;
    if (!on) mInteractionUntil = mLaunchUntil = {};
    mChanged.notify_one();
}

void Booster::run() {
    int current = 0;
    setMinimum(current);

    std::unique_lock<std::mutex> lock(mLock);
    while (true) {
        const auto now = Clock::now();
        int wanted = 0;
        Clock::time_point next = Clock::time_point::max();
        if (mInteractionUntil > now) {
            wanted = kInteraction;
            next = mInteractionUntil;
        }
        if (mLaunchUntil > now) {
            wanted = kLaunch;
            next = mLaunchUntil;
        }

        if (wanted != current) {
            current = wanted;
            lock.unlock();
            setMinimum(current);
            lock.lock();
            continue; /* the times may have changed meanwhile */
        }

        if (next == Clock::time_point::max())
            mChanged.wait(lock);
        else
            mChanged.wait_until(lock, next);
    }
}

}  // namespace aidl::android::hardware::power::impl::example
