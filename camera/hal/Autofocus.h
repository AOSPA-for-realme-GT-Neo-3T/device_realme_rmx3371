// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace camss {
// Contrast-detect autofocus for a VCM lens, with the Android AF modes,
// triggers and states (the values equal ANDROID_CONTROL_AF_*). Pure logic:
// the caller measures frames and moves the lens, so a test can drive a
// model lens through it.
//
// Searches:
//  - full: climb a 384-code grid from the lens's current position (probe
//    up, then down; follow the better side) until the score falls clearly
//    or twice, going on into the rest of the range while no peak stands
//    out, then 3 fine codes 96 apart around the coarse peak (a
//    parabola through the top three grid points), extended while the best
//    is at an end, and a parabola through the best fine three;
//  - verify: back to the code last found with this AF window (the current
//    one, or the one before it); one frame there must still score like it
//    did, else a full search. Used after a cancel, a return to a continuous
//    mode, or a return to the previous window (an app's tap-to-focus ends
//    after a few seconds back on its default window).
// The lens is reported focused only after a frame exposed at the final
// position has been seen, so a capture taken on that state is sharp.
class Autofocus {
  public:
    enum : uint8_t { kModeOff = 0, kModeAuto = 1, kModeMacro = 2, kModeVideo = 3, kModePicture = 4 };
    enum : uint8_t { kTriggerIdle = 0, kTriggerStart = 1, kTriggerCancel = 2 };
    enum : uint8_t {
        kInactive = 0, kPassiveScan = 1, kPassiveFocused = 2, kActiveScan = 3,
        kFocusedLocked = 4, kNotFocusedLocked = 5, kPassiveUnfocused = 6
    };
    static constexpr int kMaxCode = 4095, kCoarseStep = 384, kFineStep = 96;
    static constexpr int kTopCoarse = kMaxCode / kCoarseStep * kCoarseStep;
    static constexpr unsigned kMaxSamples = 32;

    // One finished search, for logging.
    struct Stats {
        char kind = 'F';  // F full, V verify (a failed verify continues as F)
        bool found = false;
        int code = 0;
        double peak = 0.0, floor = 0.0;
        unsigned moves = 0, frames = 0, samples = 0;
        int64_t ms = 0;
        int sampleCode[kMaxSamples]{};
        float sampleScore[kMaxSamples]{};
    };

    Autofocus() = default;
    Autofocus(bool hasLens, int startCode) : lens(hasLens), lensCode(startCode) {}

    // One request, in order: its AF mode and trigger and its AF window (any
    // key that is equal for equal windows), then its frame. measure(score,
    // level) must fill the window's contrast score and mean level above black;
    // it is called only for frames whose window rows were exposed after the
    // last lens move plus settleNs. frameNs is the frame's end-of-readout time
    // (0: no usable frame). Returns the code to move the lens to now, or -1.
    template <class Measure>
    int step(uint8_t mode, uint8_t trigger, uint64_t window, int64_t frameNs, int64_t nowNs,
             int64_t settleNs, bool aeSearching, Measure&& measure) {
        move = -1;
        now = nowNs;
        control(mode, trigger, window);
        if (!lens) {
            phase = Phase::Idle;
            afState = !continuous(afMode) && afMode != kModeAuto ? kInactive
                      : locked ? kFocusedLocked
                      : continuous(afMode) ? kPassiveFocused : kInactive;
            return -1;
        }
        const bool settled = frameNs > 0 && frameNs >= moveNs + settleNs;
        if (phase != Phase::Idle) ++cur.frames;
        switch (phase) {
        case Phase::Idle:
            if (watching() && settled) watch(measure, frameNs, aeSearching);
            break;
        case Phase::Wait:
            if (aeSearching && waitFrames < kMaxAeWait) {
                ++waitFrames;
                break;
            }
            begin();
            break;
        case Phase::Sweep:
        case Phase::Final:
            if (settled) {
                double s = 0.0, level = 0.0;
                measure(s, level);
                sample(s, level);
            }
            break;
        }
        if (move >= 0) {
            move = std::clamp(move, 0, kMaxCode);
            moveNs = nowNs;
            lensCode = move;
            ++cur.moves;
        }
        return move;
    }

    uint8_t state() const { return afState; }
    uint8_t mode() const { return afMode; }
    bool moving() const { return phase == Phase::Sweep || (phase == Phase::Final && finalMove); }
    bool searching() const { return phase != Phase::Idle; }
    bool hasLens() const { return lens; }
    int code() const { return lensCode; }
    // True once per finished search; last() then describes it.
    bool takeFinished() {
        const bool f = finished;
        finished = false;
        return f;
    }
    const Stats& last() const { return stats; }

  private:
    enum class Phase { Idle, Wait, Sweep, Final };
    enum class Kind { Full, Verify };
    // The result of the last search with one AF window.
    struct Memo {
        uint64_t window = 0;
        bool valid = false, found = false;
        int code = 0;
        double score = 0.0, level = 0.0, peak = 0.0;
    };
    static constexpr unsigned kMaxAeWait = 8, kWatchEvery = 2, kMaxExtend = 2;
    // A peak is clear when it stands this far above the lowest score seen;
    // a search finds focus when its peak stands kMinRatio above it.
    // A probe sets the climb's direction only when kProbeGain better.
    static constexpr double kMinScore = 0.015, kMinRatio = 1.08, kClearRatio = 1.15;
    static constexpr double kProbeGain = 1.03;

    static bool continuous(uint8_t m) { return m == kModeVideo || m == kModePicture; }
    bool watching() const { return continuous(afMode) && !locked && haveResult; }
    // Check the last result found with this window if there is one, else search.
    Kind restartKind() const { return ref.valid && ref.found ? Kind::Verify : Kind::Full; }

    void control(uint8_t mode, uint8_t trigger, uint64_t window) {
        if (mode != kModeOff && mode != kModeAuto && !continuous(mode)) mode = kModeAuto;
        const bool windowChanged = window != ref.window;
        if (windowChanged) {
            // Keep the result of one other window: an app returns from a
            // tapped region to its default window after a few seconds.
            if (other.valid && other.window == window) {
                std::swap(ref, other);
            } else {
                other = ref;
                ref = Memo{};
                ref.window = window;
            }
        }
        const bool again = restart;
        restart = false;
        if (mode != afMode && mode == kModeAuto && lockPending && searching()) {
            // A tap can reach us as a trigger in the continuous mode, with
            // AUTO only from the next request: carry the triggered scan over
            // (it locks when done), or the app waits for a lock that never comes.
            afMode = mode;
            lockPending = false;
            afState = kActiveScan;
        } else if (mode != afMode) {
            afMode = mode;
            phase = Phase::Idle;
            locked = lockPending = false;
            afState = kInactive;
            if (continuous(mode)) startSearch(restartKind());
        } else if (continuous(mode) && !locked && (windowChanged || (again && !searching()))) {
            startSearch(restartKind());
        }
        if (trigger == kTriggerStart) {
            start();
        } else if (trigger == kTriggerCancel) {
            phase = Phase::Idle;
            locked = lockPending = false;
            afState = kInactive;
            unsettled = false;
            changed = calm = back = 0;
            restart = continuous(afMode);
        }
    }

    void start() {
        if (afMode == kModeAuto) {
            locked = lockPending = false;
            if (!lens) {
                locked = true;
                return;
            }
            startSearch(restartKind());
        } else if (continuous(afMode) && !locked) {
            if (!lens) {
                locked = true;
            } else if (searching()) {
                if (afMode == kModeVideo) {
                    phase = Phase::Idle;
                    locked = true;
                    afState = kNotFocusedLocked;
                } else {
                    lockPending = true;
                }
            } else if (haveResult) {
                locked = true;
                afState = found ? kFocusedLocked : kNotFocusedLocked;
                unsettled = false;
                changed = calm = back = 0;
            } else {
                startSearch(Kind::Full);
                lockPending = true;
            }
        }
    }

    void startSearch(Kind k) {
        if (!lens) return;
        kind = k;
        fine = false;
        idx = 0;
        best = -1;
        dir = 0;
        declines = 0;
        extended = 0;
        codes[0] = k == Kind::Full
                       ? std::clamp((lensCode + kCoarseStep / 2) / kCoarseStep * kCoarseStep, 0,
                                    kTopCoarse)
                       : ref.code;
        count = 1;  // the climb adds codes as it goes
        phase = Phase::Wait;
        waitFrames = 0;
        afState = afMode == kModeAuto ? kActiveScan : kPassiveScan;
        unsettled = false;
        changed = calm = back = 0;
        if (!widening) {
            cur = Stats{};
            startNs = now;
            lowest = 1e30;
        }
        cur.kind = k == Kind::Full ? 'F' : 'V';
    }

    void begin() {
        if (kind == Kind::Verify) {
            phase = Phase::Final;
            finalCode = ref.code;
            peakScore = ref.peak;
            found = ref.found;
            finalMove = ref.code != lensCode;
            if (finalMove) move = ref.code;
            return;
        }
        phase = Phase::Sweep;
        idx = 0;
        best = -1;
        seenLo = seenHi = codes[0];
        move = codes[0];
    }

    void widen() {
        widening = true;
        startSearch(Kind::Full);
        widening = false;
        begin();
    }

    int find(int code) const {
        for (unsigned i = 0; i < idx; ++i)
            if (codes[i] == code) return static_cast<int>(i);
        return -1;
    }

    // Offset of a parabola's vertex through (-1, a), (0, b), (+1, c), within
    // half a step; 0 unless b is the highest of the three.
    static double vertex(double a, double b, double c) {
        const double d = a - 2.0 * b + c;
        if (d >= 0.0 || b < a || b < c) return 0.0;
        return std::clamp(0.5 * (a - c) / d, -0.5, 0.5);
    }

    // Fine codes around center; one the lens is at (score atScore) counts as measured.
    void startFine(int center, int at, double atScore) {
        fine = true;
        const int lo = std::clamp(center - kFineStep, 0, kMaxCode - 2 * kFineStep);
        unsigned n = 0;
        for (int k = 0; k < 3; ++k)
            if (lo + k * kFineStep == at) {
                codes[n] = at;
                scores[n++] = atScore;
            }
        idx = n;
        best = n ? 0 : -1;
        for (int k = 0; k < 3; ++k)
            if (lo + k * kFineStep != at) codes[n++] = lo + k * kFineStep;
        count = n;
        declines = 0;
        extended = 0;
        move = codes[idx];
    }

    void sample(double s, double level) {
        if (cur.samples < kMaxSamples) {
            cur.sampleCode[cur.samples] = lensCode;
            cur.sampleScore[cur.samples] = static_cast<float>(s);
            ++cur.samples;
        }
        if (phase == Phase::Final) {
            if (kind == Kind::Verify &&
                (s < 0.8 * ref.score ||
                 std::fabs(level - ref.level) > 0.25 * std::max(8.0, ref.level))) {
                widen();
                return;
            }
            finish(s, level);
            return;
        }
        lowest = std::min(lowest, s);
        scores[idx] = s;
        const double before = best < 0 ? 0.0 : scores[best];
        const bool better = best < 0 || s > before;
        if (better) {
            best = static_cast<int>(idx);
            declines = 0;
        } else {
            ++declines;
        }
        ++idx;
        if (!fine) {
            const int at = codes[idx - 1], start = codes[0];
            seenLo = std::min(seenLo, at);
            seenHi = std::max(seenHi, at);
            int next = -1;
            if (dir == 0) {
                // Probe up from the start, then down; climb towards a side
                // that is better by more than noise.
                if (idx == 1) {
                    next = start + kCoarseStep <= kTopCoarse ? start + kCoarseStep
                                                             : start - kCoarseStep;
                } else if (better && s > kProbeGain * before) {
                    dir = at > start ? 1 : -1;
                    next = at + dir * kCoarseStep;
                } else if (idx == 2 && at > start) {
                    next = start - kCoarseStep;
                }
            } else if (declines < 2 && s >= 0.85 * scores[best]) {
                next = at + dir * kCoarseStep;
            }
            if (next > kTopCoarse) next = -1;
            if (next < 0 && scores[best] < kClearRatio * lowest) {
                // No clear peak in what has been seen (a narrow peak far away
                // leaves the start flat): go on into the rest of the range.
                const bool up = seenHi + kCoarseStep <= kTopCoarse;
                const bool down = seenLo - kCoarseStep >= 0;
                const bool upFirst = dir > 0 || (dir == 0 && kTopCoarse - seenHi >= seenLo);
                if (up && (upFirst || !down)) {
                    dir = 1;
                    next = seenHi + kCoarseStep;
                } else if (down) {
                    dir = -1;
                    next = seenLo - kCoarseStep;
                }
                declines = 0;
            }
            if (next >= 0 && idx + 8 < kMaxSamples) {
                codes[idx] = next;
                count = idx + 1;
                move = next;
                return;
            }
            const int b = codes[best];
            const int lo = find(b - kCoarseStep), hi = find(b + kCoarseStep);
            const double off = lo >= 0 && hi >= 0 ? vertex(scores[lo], scores[best], scores[hi]) : 0.0;
            startFine(b + static_cast<int>(std::lround(off * kCoarseStep)), at, s);
            return;
        }
        if (idx < count) {
            move = codes[idx];
            return;
        }
        // Fine codes measured: extend past an end that holds the best.
        const int b = codes[best];
        const int lo = find(b - kFineStep), hi = find(b + kFineStep);
        if ((lo < 0 || hi < 0) && extended < kMaxExtend && count < kMaxSamples) {
            const int next = lo < 0 ? b - kFineStep : b + kFineStep;
            if (next >= 0 && next <= kMaxCode) {
                ++extended;
                codes[count++] = next;
                move = next;
                return;
            }
        }
        const double peak = scores[best];
        int code = b;
        if (lo >= 0 && hi >= 0)
            code += static_cast<int>(std::lround(vertex(scores[lo], peak, scores[hi]) * kFineStep));
        found = peak >= kMinScore && peak >= kMinRatio * lowest;
        finalCode = code;
        peakScore = peak;
        phase = Phase::Final;
        finalMove = code != lensCode;
        if (finalMove) move = code;
    }

    void finish(double s, double level) {
        phase = Phase::Idle;
        finalMove = false;
        haveResult = true;
        ref.valid = true;
        ref.found = found;
        ref.code = lensCode;
        ref.score = lastScore = s;
        ref.level = lastLevel = level;
        ref.peak = found ? peakScore : 0.0;
        watchSkip = kWatchEvery;
        unsettled = false;
        changed = calm = back = 0;
        if (afMode == kModeAuto || lockPending) {
            locked = true;
            lockPending = false;
            afState = found ? kFocusedLocked : kNotFocusedLocked;
        } else {
            afState = found ? kPassiveFocused : kPassiveUnfocused;
        }
        cur.found = found;
        cur.code = lensCode;
        cur.peak = peakScore;
        cur.floor = lowest < 1e29 ? lowest : s;
        cur.ms = (now - startNs) / 1000000;
        stats = cur;
        finished = true;
    }

    // Continuous modes: rescan once the scene has changed and then held still.
    template <class Measure>
    void watch(Measure& measure, int64_t frameNs, bool aeSearching) {
        if (watchSkip) {
            --watchSkip;
            return;
        }
        watchSkip = kWatchEvery;
        double s = 0.0, level = 0.0;
        measure(s, level);
        if (aeSearching) {
            // Exposure is moving: follow its level instead of calling it a new scene.
            ref.level = lastLevel = level;
            lastScore = s;
            return;
        }
        const bool change = (s < 0.7 * ref.score && ref.score - s > 0.5 * kMinScore) ||
                            std::fabs(level - ref.level) > 0.25 * std::max(8.0, ref.level);
        if (!unsettled) {
            changed = change ? changed + 1 : 0;
            if (changed >= 2) {
                unsettled = true;
                calm = back = 0;
                unsettledNs = frameNs;
            }
        } else if (!change) {
            calm = 0;
            if (++back >= 2) {
                unsettled = false;
                changed = 0;
            }
        } else {
            back = 0;
            const bool still = std::fabs(level - lastLevel) < 0.06 * std::max(8.0, lastLevel) &&
                               std::fabs(s - lastScore) <= 0.15 * std::max(s, lastScore) + 0.002;
            calm = still ? calm + 1 : 0;
            if (calm >= 2 || frameNs - unsettledNs > 2000000000LL) startSearch(Kind::Full);
        }
        lastScore = s;
        lastLevel = level;
    }

    bool lens = false;
    int lensCode = 1024;
    int64_t moveNs = 0, now = 0, startNs = 0, unsettledNs = 0;
    int move = -1;
    Phase phase = Phase::Idle;
    Kind kind = Kind::Full;
    uint8_t afMode = kModeOff, afState = kInactive;
    bool locked = false, lockPending = false, restart = false, widening = false;
    bool haveResult = false, found = false, fine = false, finished = false, finalMove = false;
    Memo ref, other;  // this window's last result, and one other window's
    unsigned waitFrames = 0, count = 0, idx = 0, declines = 0, extended = 0;
    int best = -1, dir = 0, seenLo = 0, seenHi = 0;
    int codes[kMaxSamples]{};
    double scores[kMaxSamples]{};
    int finalCode = 0;
    double peakScore = 0.0, lowest = 1e30;
    double lastScore = 0.0, lastLevel = 0.0;
    unsigned watchSkip = 0, changed = 0, calm = 0, back = 0;
    bool unsettled = false;
    Stats cur, stats;
};
}  // namespace camss
