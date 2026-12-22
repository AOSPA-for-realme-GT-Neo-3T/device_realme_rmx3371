// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace camss {
// The rear flash: two white LED channels on PM8150L, one LED class device
// ("white:flash"). The HAL drives it in torch mode only: brightness 0..255 is
// 0..600 mA (the vendor torch current). Capture flash is a pre-flash: the LED
// goes on at the precapture trigger, AE settles with it on, the still frame is
// taken in that light and the LED then goes off.
class FlashLed {
  public:
    static FlashLed& instance() {
        static FlashLed led;
        return led;
    }
    bool available() const { return fd >= 0; }
    const std::string& name() const { return ledName; }
    // value 0..255 (scaled to max_brightness). Writes only on a change.
    bool set(int value) {
        std::lock_guard<std::mutex> l(m);
        if (fd < 0) return false;
        value = std::clamp(value, 0, 255);
        if (value == last) return true;
        const int raw = (value * maxBrightness + 127) / 255;
        char buf[16];
        const int n = snprintf(buf, sizeof(buf), "%d\n", raw);
        if (pwrite(fd, buf, n, 0) != n) return false;
        last = value;
        return true;
    }
    int value() const { return last < 0 ? 0 : last; }

  private:
    FlashLed() {
        DIR* d = opendir("/sys/class/leds");
        if (!d) return;
        std::vector<std::string> names;
        while (dirent* e = readdir(d)) {
            const std::string n = e->d_name;
            if (n.find(":flash") != std::string::npos || n.find(":torch") != std::string::npos)
                names.push_back(n);
        }
        closedir(d);
        std::sort(names.begin(), names.end());
        for (const auto& n : names) {
            const std::string base = "/sys/class/leds/" + n + "/";
            const int f = open((base + "brightness").c_str(), O_WRONLY | O_CLOEXEC);
            if (f < 0) continue;
            int max = 255;
            if (FILE* mf = fopen((base + "max_brightness").c_str(), "re")) {
                if (fscanf(mf, "%d", &max) != 1 || max <= 0) max = 255;
                fclose(mf);
            }
            fd = f;
            maxBrightness = max;
            ledName = n;
            break;
        }
    }
    int fd = -1, last = -1, maxBrightness = 255;
    std::string ledName;
    std::mutex m;
};

// Torch (flashlight) for the cameras that share the LED. Status values are
// AIDL TorchModeStatus. Only the camera the torch was turned on through reports
// AVAILABLE_ON; the others sharing the LED stay AVAILABLE_OFF, so a client
// that tracks one camera id sees only its own changes. Any rear session makes
// every torch NOT_AVAILABLE until the last one closes. Statuses are sent only
// on a change, in order (one operation at a time, callbacks included).
class TorchHub {
  public:
    static constexpr int kLevels = 5, kDefaultLevel = 5;
    enum Result { kOk = 0, kInUse = 1, kFailed = 2 };
    enum Status { kNotAvailable = 0, kAvailableOff = 1, kAvailableOn = 2 };
    using Notify = std::function<void(int publicId, int status)>;
    using LedSet = std::function<bool(int value)>;
    static TorchHub& instance() {
        static TorchHub hub;
        return hub;
    }
    // The real LED, or a stand-in for tests.
    explicit TorchHub(LedSet set = nullptr)
        : led(set ? std::move(set) : [](int v) { return FlashLed::instance().set(v); }) {}
    static int brightness(int level) { return std::clamp(level, 1, kLevels) * 255 / kLevels; }
    void addCamera(int publicId) {
        std::lock_guard<std::mutex> l(m);
        cams.push_back({publicId, kAvailableOff});
    }
    void setNotify(Notify n) {
        std::lock_guard<std::mutex> l(m);
        notify = std::move(n);
    }
    int level() {
        std::lock_guard<std::mutex> l(m);
        return lvl;
    }
    int status(int publicId) {
        std::lock_guard<std::mutex> l(m);
        for (const Cam& c : cams)
            if (c.id == publicId) return c.status;
        return -1;
    }
    Result setTorch(int publicId, bool enable, int level) {
        std::lock_guard<std::mutex> op(opMutex);
        Changes ch;
        {
            std::lock_guard<std::mutex> l(m);
            if (sessions > 0) return kInUse;
            // Off resets the strength to the default (as Android specifies).
            const int next = enable ? std::clamp(level, 1, kLevels) : kDefaultLevel;
            if (!led(enable ? brightness(next) : 0)) return kFailed;
            lvl = next;
            for (Cam& c : cams)
                change(ch, c, enable && c.id == publicId ? kAvailableOn : kAvailableOff);
        }
        deliver(ch);
        return kOk;
    }
    // A session that uses the LED: the torch goes off and is unavailable
    // until the last such session closes.
    void sessionOpened() {
        std::lock_guard<std::mutex> op(opMutex);
        Changes ch;
        {
            std::lock_guard<std::mutex> l(m);
            ++sessions;
            led(0);
            lvl = kDefaultLevel;
            for (Cam& c : cams) change(ch, c, kNotAvailable);
        }
        deliver(ch);
    }
    void sessionClosed() {
        std::lock_guard<std::mutex> op(opMutex);
        Changes ch;
        {
            std::lock_guard<std::mutex> l(m);
            if (sessions > 0) --sessions;
            if (sessions > 0) return;
            led(0);
            for (Cam& c : cams) change(ch, c, kAvailableOff);
        }
        deliver(ch);
    }

  private:
    struct Cam {
        int id, status;
    };
    using Changes = std::vector<std::pair<int, int>>;
    static void change(Changes& ch, Cam& c, int s) {
        if (c.status == s) return;
        c.status = s;
        ch.emplace_back(c.id, s);
    }
    void deliver(const Changes& ch) {
        Notify n;
        {
            std::lock_guard<std::mutex> l(m);
            n = notify;
        }
        if (n)
            for (const auto& [id, s] : ch) n(id, s);
    }
    std::mutex opMutex, m;
    LedSet led;
    Notify notify;
    std::vector<Cam> cams;
    int lvl = kDefaultLevel, sessions = 0;
};

// Per-session flash and AE-state logic (pure; no I/O). One step per request,
// on the request thread, after AE has metered the request's frame.
class FlashControl {
  public:
    // ANDROID_* values (the session asserts them against Android's).
    enum : uint8_t { kAeOff = 0, kAeOn = 1, kAeAutoFlash = 2, kAeAlwaysFlash = 3 };
    enum : uint8_t { kFlashOff = 0, kFlashSingle = 1, kFlashTorch = 2 };
    enum : uint8_t { kPrecaptureIdle = 0, kPrecaptureStart = 1, kPrecaptureCancel = 2 };
    enum : uint8_t { kIntentPreview = 1, kIntentStill = 2 };
    enum : uint8_t {
        kAeInactive = 0, kAeSearching = 1, kAeConverged = 2, kAeFlashRequired = 4, kAePrecapture = 5
    };
    enum : uint8_t { kFlashUnavailable = 0, kFlashReady = 2, kFlashFired = 3, kFlashPartial = 4 };
    static constexpr int kFull = 255;                       // pre-flash, capture and FLASH_MODE torch
    static constexpr int64_t kRiseNs = 5000000;             // LED on to full light
    static constexpr int64_t kReadoutNs = 33333333;         // timestamp is the end of readout
    static constexpr int64_t kPreflashMaxNs = 2000000000;   // give up waiting for AE
    static constexpr int64_t kArmedMaxNs = 4000000000;      // no capture came
    static constexpr int64_t kMeterMaxNs = 1000000000;      // precapture without flash
    static constexpr unsigned kLitFrames = 4;               // lit frames before AE may count
    static constexpr double kDarkOn = 4.0, kDarkOff = 3.0;  // need: x (max lines at 1x gain)

    struct Request {
        uint8_t aeMode = kAeOn, flashMode = kFlashOff, precapture = kPrecaptureIdle,
                intent = kIntentPreview;
    };
    struct Frame {
        int64_t endNs = 0;       // buffer timestamp (0: no usable frame)
        int64_t exposureNs = 0;
        int64_t nowNs = 0;
        bool aeStable = false;
        double need = -1.0;      // exposure the scene needs, see OmniExposure::need()
    };
    struct Decision {
        int led = 0;
        uint8_t aeState = kAeSearching, flashState = kFlashUnavailable;
        const char* event = nullptr;
        bool lit = false;
        unsigned litFrames = 0;
    };

    FlashControl() = default;
    explicit FlashControl(bool hasFlash) : flash(hasFlash) {}
    bool hasFlash() const { return flash; }
    bool dark() const { return isDark; }
    int led() const { return level; }
    // Stream off / flush: the LED is off, no sequence is running.
    void off(int64_t nowNs) {
        phase = Phase::Idle;
        apply(0, nowNs);
    }

    Decision step(const Request& r, const Frame& f) {
        Decision d;
        const bool flashAe = flash && (r.aeMode == kAeAutoFlash || r.aeMode == kAeAlwaysFlash);
        // How the LED lit this frame: its state before this request changes it.
        const int64_t start = f.endNs - kReadoutNs - f.exposureNs;
        const bool usable = f.endNs > 0;
        const bool lit = usable && level > 0 && changedNs + kRiseNs <= start;
        const bool partial = usable && !lit && changedNs > start - kRiseNs && changedNs < f.endNs &&
                             (level > 0 || before > 0);
        if (lit) ++litFrames;
        d.lit = lit;
        d.flashState = !flash ? kFlashUnavailable : lit ? kFlashFired
                                                   : partial ? kFlashPartial : kFlashReady;
        // Scene darkness from frames the LED did not light, once AE has settled.
        if (usable && level == 0 && changedNs <= start && f.aeStable && f.need >= 0.0) {
            if (!isDark && f.need > kDarkOn) isDark = true;
            else if (isDark && f.need < kDarkOff) isDark = false;
        }

        if (r.precapture == kPrecaptureCancel && phase != Phase::Idle) {
            phase = Phase::Idle;
            d.event = "precapture cancelled";
        }
        if (r.precapture == kPrecaptureStart) {
            const bool want = flash && (r.aeMode == kAeAlwaysFlash ||
                                        (r.aeMode == kAeAutoFlash && isDark));
            phase = want ? Phase::Preflash : Phase::Metering;
            phaseNs = f.nowNs;
            if (want) litFrames = level > 0 ? litFrames : 0;
            d.event = want ? "pre-flash on" : "precapture without flash";
        }

        uint8_t ae = !f.aeStable ? kAeSearching
                     : (flash && r.aeMode == kAeAutoFlash && isDark) ? kAeFlashRequired
                                                                      : kAeConverged;
        const uint8_t armedAe = r.aeMode == kAeAutoFlash ? kAeFlashRequired : kAeConverged;
        int want = 0;
        const bool capture = r.intent == kIntentStill && flashAe;
        switch (phase) {
        case Phase::Metering:
            if (f.aeStable || f.nowNs - phaseNs > kMeterMaxNs) phase = Phase::Idle;
            else ae = kAePrecapture;
            break;
        case Phase::Preflash:
            want = kFull;
            if (capture) {
                phase = Phase::Idle;
                want = 0;
                ae = armedAe;
                d.event = lit ? "flash capture lit (AE not settled)" : "flash capture NOT lit";
            } else if ((litFrames >= kLitFrames && f.aeStable) ||
                       f.nowNs - phaseNs > kPreflashMaxNs) {
                phase = Phase::Armed;
                phaseNs = f.nowNs;
                ae = armedAe;
                d.event = f.aeStable ? "pre-flash metered" : "pre-flash timed out";
            } else {
                ae = kAePrecapture;
            }
            break;
        case Phase::Armed:
            want = kFull;
            ae = armedAe;
            if (capture) {
                phase = Phase::Idle;
                want = 0;
                d.event = lit ? "flash capture lit" : "flash capture NOT lit";
            } else if (!flashAe || f.nowNs - phaseNs > kArmedMaxNs) {
                phase = Phase::Idle;
                want = 0;
                d.event = "flash disarmed (no capture)";
            }
            break;
        case Phase::Idle:
            if (capture && r.aeMode == kAeAlwaysFlash) d.event = "flash capture without precapture";
            break;
        }
        // FLASH_MODE torch/single while AE does not own the flash.
        if (phase == Phase::Idle && flash && !flashAe &&
            (r.flashMode == kFlashTorch || r.flashMode == kFlashSingle))
            want = kFull;
        if (r.aeMode == kAeOff) ae = kAeInactive;
        apply(want, f.nowNs);
        d.led = level;
        d.aeState = ae;
        d.litFrames = litFrames;
        return d;
    }

  private:
    enum class Phase { Idle, Metering, Preflash, Armed };
    void apply(int want, int64_t nowNs) {
        if (want == level) return;
        before = level;
        level = want;
        changedNs = nowNs;
        litFrames = 0;
    }
    bool flash = false, isDark = false;
    Phase phase = Phase::Idle;
    int level = 0, before = 0;
    int64_t changedNs = 0, phaseNs = 0;
    unsigned litFrames = 0;
};
}  // namespace camss
