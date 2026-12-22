// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include "Autofocus.h"

namespace camss {
// Drives Autofocus through a model lens: a frame every 33 ms, a contrast
// peak at the subject's code with 2% noise, and a lens that settles 60 ms
// after a move. Used by the provider self-test and the host test.
struct AutofocusModel {
    Autofocus af{true, 1024};
    int peak = 700;
    double floor = 0.02, height = 0.18, width = 260.0;
    bool flat = false;
    double level = 200.0;
    uint64_t win = 1;  // AF window key
    int lensAt = 1024;
    int64_t t = 1000000000LL, movedNs = 0;
    unsigned seed = 12345, early = 0, moves = 0;
    static constexpr int64_t kSettleNs = 60000000;

    double noise() {
        seed = seed * 1103515245u + 12345u;
        return static_cast<double>((seed >> 16) & 0x7fff) / 32768.0 - 0.5;
    }
    double score() {
        const double x = (lensAt - peak) / width;
        const double s = flat ? floor : floor + height * std::exp(-x * x);
        return s * (1.0 + 0.04 * noise());
    }
    uint8_t run(uint8_t mode, uint8_t trigger = Autofocus::kTriggerIdle, bool ae = false) {
        t += 33333333;
        const int code = af.step(mode, trigger, win, t, t + 1000000, kSettleNs, ae,
                                 [&](double& s, double& l) {
                                     if (t < movedNs + kSettleNs) ++early;
                                     s = score();
                                     l = level;
                                 });
        if (code >= 0) {
            lensAt = code;
            movedNs = t + 1000000;
            ++moves;
        }
        return af.state();
    }
    // Runs until the state is in want (a bit mask of states), for at most n frames.
    bool until(uint8_t mode, unsigned want, unsigned n, unsigned* used = nullptr) {
        for (unsigned i = 1; i <= n; ++i) {
            if (want & (1u << run(mode))) {
                if (used) *used = i;
                return true;
            }
        }
        return false;
    }
};

// 0 on success. worstFrames: most frames from a new scan to focused (incl. 5
// frames of waiting for AE); worstError: largest distance from the peak in codes.
inline int autofocusModelTest(unsigned* worstFrames, int* worstError) {
    using A = Autofocus;
    const unsigned focused = 1u << A::kPassiveFocused;
    *worstFrames = 0;
    *worstError = 0;
    for (int peak : {150, 700, 1500, 2600, 3900}) {
        AutofocusModel m;
        m.peak = peak;
        // Waits for AE before moving the lens, already reporting a scan.
        for (int i = 0; i < 5; ++i)
            if (m.run(A::kModePicture, A::kTriggerIdle, true) != A::kPassiveScan ||
                m.lensAt != 1024) return 30;
        unsigned used = 0;
        if (!m.until(A::kModePicture, focused, 60, &used)) return 31;
        const int err = std::abs(m.af.code() - peak);
        if (err > 40 || m.early) return 32;
        *worstFrames = std::max(*worstFrames, used + 5);
        *worstError = std::max(*worstError, err);
    }
    {
        // Trigger when focused locks at once; the lens then holds through a
        // scene change. Cancel reports INACTIVE, then a scan checks the old
        // focus, finds it gone and searches.
        AutofocusModel m;
        if (!m.until(A::kModePicture, focused, 60)) return 33;
        if (m.run(A::kModePicture, A::kTriggerStart) != A::kFocusedLocked) return 34;
        m.peak = 2600;
        m.level = 120.0;
        const int held = m.lensAt;
        for (int i = 0; i < 40; ++i)
            if (m.run(A::kModePicture) != A::kFocusedLocked || m.lensAt != held) return 35;
        if (m.run(A::kModePicture, A::kTriggerCancel) != A::kInactive) return 36;
        if (m.run(A::kModePicture) != A::kPassiveScan) return 37;
        if (!m.until(A::kModePicture, focused, 60) || std::abs(m.af.code() - 2600) > 40)
            return 38;
        // Cancel again with the subject unchanged: one frame confirms it, no move.
        if (m.run(A::kModePicture, A::kTriggerCancel) != A::kInactive) return 39;
        const unsigned moves = m.moves;
        unsigned used = 0;
        if (!m.until(A::kModePicture, focused, 4, &used) || m.moves != moves) return 40;
    }
    {
        // Continuous AF watches the scene and refocuses on a new subject.
        AutofocusModel m;
        if (!m.until(A::kModePicture, focused, 60)) return 41;
        m.peak = 2600;
        m.level = 140.0;
        bool rescan = false;
        for (int i = 0; i < 40 && !rescan; ++i) rescan = m.run(A::kModePicture) == A::kPassiveScan;
        if (!rescan || !m.until(A::kModePicture, focused, 60) || std::abs(m.af.code() - 2600) > 40)
            return 42;
        // A steady scene causes no further moves.
        const int held = m.lensAt;
        for (int i = 0; i < 60; ++i)
            if (m.run(A::kModePicture) != A::kPassiveFocused || m.lensAt != held) return 43;
    }
    {
        // AUTO: idle until triggered, then scans and stays locked. A second
        // trigger with the same window and subject locks again without moving.
        AutofocusModel m;
        m.peak = 1500;
        for (int i = 0; i < 20; ++i)
            if (m.run(A::kModeAuto) != A::kInactive || m.lensAt != 1024) return 44;
        m.win = 2;
        if (m.run(A::kModeAuto, A::kTriggerStart) != A::kActiveScan) return 45;
        if (!m.until(A::kModeAuto, 1u << A::kFocusedLocked, 60) || std::abs(m.af.code() - 1500) > 40)
            return 46;
        const int held = m.lensAt;
        for (int i = 0; i < 10; ++i)
            if (m.run(A::kModeAuto) != A::kFocusedLocked || m.lensAt != held) return 47;
        if (m.run(A::kModeAuto, A::kTriggerCancel) != A::kInactive) return 47;
        if (m.run(A::kModeAuto, A::kTriggerStart) != A::kActiveScan) return 47;
        if (!m.until(A::kModeAuto, 1u << A::kFocusedLocked, 4) || m.lensAt != held) return 47;
        // A new subject then needs a new trigger: the lock holds.
        m.peak = 300;
        for (int i = 0; i < 30; ++i)
            if (m.run(A::kModeAuto) != A::kFocusedLocked || m.lensAt != held) return 47;
    }
    {
        // A trigger during a picture scan locks when the scan ends.
        AutofocusModel m;
        m.peak = 2000;
        m.run(A::kModePicture);
        m.run(A::kModePicture);
        if (m.run(A::kModePicture, A::kTriggerStart) != A::kPassiveScan) return 48;
        if (!m.until(A::kModePicture, 1u << A::kFocusedLocked, 60) || std::abs(m.af.code() - 2000) > 40)
            return 49;
    }
    {
        // A tap as CameraX may send it: the new window and the trigger in the
        // continuous mode, AUTO from the next request. The scan carries on
        // and locks; cancel and back to continuous only checks the result.
        AutofocusModel m;
        if (!m.until(A::kModePicture, focused, 60)) return 57;
        const int first = m.lensAt;
        m.peak = 2600;
        m.level = 150.0;
        m.win = 2;
        if (m.run(A::kModePicture, A::kTriggerStart) != A::kPassiveScan) return 57;
        if (m.run(A::kModeAuto) != A::kActiveScan) return 57;
        if (!m.until(A::kModeAuto, 1u << A::kFocusedLocked, 60) || std::abs(m.af.code() - 2600) > 40)
            return 57;
        const unsigned moves = m.moves;
        if (m.run(A::kModeAuto, A::kTriggerCancel) != A::kInactive) return 58;
        if (m.run(A::kModePicture) != A::kPassiveScan) return 58;
        if (!m.until(A::kModePicture, focused, 4) || m.moves != moves) return 58;
        // Back on the first window and subject: one move back to its code.
        m.peak = 700;
        m.level = 200.0;
        m.win = 1;
        if (m.run(A::kModePicture) != A::kPassiveScan) return 59;
        if (!m.until(A::kModePicture, focused, 5) || m.moves != moves + 1 || m.lensAt != first)
            return 59;
    }
    {
        // A trigger during a video scan locks at once.
        AutofocusModel m;
        m.peak = 2000;
        m.run(A::kModeVideo);
        m.run(A::kModeVideo);
        if (m.run(A::kModeVideo, A::kTriggerStart) != A::kNotFocusedLocked) return 50;
    }
    {
        // No contrast anywhere: unfocused, and a trigger locks as not focused.
        AutofocusModel m;
        m.flat = true;
        if (!m.until(A::kModePicture, 1u << A::kPassiveUnfocused, 90)) return 51;
        if (m.run(A::kModePicture, A::kTriggerStart) != A::kNotFocusedLocked) return 52;
    }
    {
        // A camera without a lens reports fixed focus.
        AutofocusModel m;
        m.af = Autofocus(false, 0);
        if (m.run(A::kModePicture) != A::kPassiveFocused) return 53;
        if (m.run(A::kModePicture, A::kTriggerStart) != A::kFocusedLocked) return 54;
        if (m.run(A::kModeOff) != A::kInactive || m.lensAt != 1024) return 55;
    }
    for (int peak : {600, 2900}) {
        // A deep scene: a broad, shallow peak over a high floor.
        AutofocusModel m;
        m.peak = peak;
        m.floor = 0.06;
        m.height = 0.03;
        m.width = 900.0;
        if (!m.until(A::kModePicture, focused, 60) || std::abs(m.af.code() - peak) > 150) return 56;
    }
    return 0;
}
}  // namespace camss
