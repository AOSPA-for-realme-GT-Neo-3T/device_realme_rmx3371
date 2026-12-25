/*
 * Copyright (C) 2026 bibindasb
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace aidl::android::hardware::power::impl::example {

/*
 * Android's hints that something visible is going on: a touch, a fling, an
 * animation, the start of an app. For that long, whatever the user sees gets a
 * minimum speed (uclamp.min of the cgroups "top-app" and "foreground", which
 * has SurfaceFlinger and SystemUI). Otherwise a core only speeds up after the
 * first frames were late, and at 120 Hz there are 8 ms for each.
 *
 * Measured with the notification shade: 3.3 % late frames without a minimum,
 * 1.4 % with 25 or 40, 0.9 % with 60.
 */
class Booster {
  public:
    Booster();

    void interaction(std::chrono::milliseconds duration);
    void frameAfterPause();
    void launch(bool on);
    void screen(bool on);

  private:
    using Clock = std::chrono::steady_clock;

    void extend(Clock::time_point& until, std::chrono::milliseconds duration);
    void run();

    std::mutex mLock;
    std::condition_variable mChanged;
    Clock::time_point mInteractionUntil;
    Clock::time_point mLaunchUntil;
    bool mScreenOn = true;
    std::thread mThread;
};

}  // namespace aidl::android::hardware::power::impl::example
