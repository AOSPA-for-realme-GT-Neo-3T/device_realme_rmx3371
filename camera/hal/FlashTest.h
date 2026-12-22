// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstring>
#include <utility>
#include <vector>
#include "Flash.h"

namespace camss {
// Drives FlashControl through a model camera: a frame every 33 ms (20 ms
// exposure), processed 2 ms after its readout ends. AE settles after
// `stableAfter` frames of unchanged light; a lit scene needs little exposure.
struct FlashModel {
    using FC = FlashControl;
    FC fc;
    int64_t t = 1000000000LL, changedNs = 0;
    int led = 0, lastLight = -1;
    unsigned same = 0, stableAfter = 6;
    double ambientNeed = 1.0;
    explicit FlashModel(bool flash) : fc(flash) {}
    FC::Decision run(uint8_t ae, uint8_t flashMode = FC::kFlashOff,
                     uint8_t precapture = FC::kPrecaptureIdle, uint8_t intent = FC::kIntentPreview) {
        t += 33333333;
        FC::Frame f;
        f.endNs = t;
        f.exposureNs = 20000000;
        f.nowNs = t + 2000000;
        const int64_t start = f.endNs - FC::kReadoutNs - f.exposureNs;
        const int light = led > 0 && changedNs + FC::kRiseNs <= start ? 2
                          : changedNs > start - FC::kRiseNs && changedNs < f.endNs ? 1 : 0;
        same = light == lastLight ? same + 1 : 0;
        lastLight = light;
        f.aeStable = same >= stableAfter;
        f.need = light == 2 ? 0.5 : ambientNeed;
        FC::Request r;
        r.aeMode = ae;
        r.flashMode = flashMode;
        r.precapture = precapture;
        r.intent = intent;
        const auto d = fc.step(r, f);
        if (d.led != led) {
            led = d.led;
            changedNs = f.nowNs;
        }
        return d;
    }
    // Repeating preview until AE state `want`, at most n frames.
    bool until(uint8_t ae, uint8_t want, unsigned n, unsigned* used = nullptr) {
        for (unsigned i = 1; i <= n; ++i) {
            if (run(ae).aeState == want) {
                if (used) *used = i;
                return true;
            }
        }
        return false;
    }
};

// 0 on success. preflashFrames: frames from the precapture trigger to the
// armed state in the always-flash test.
inline int flashModelTest(unsigned* preflashFrames) {
    using FC = FlashControl;
    {
        // Bright scene, plain AE: converges, LED stays off, flash ready.
        FlashModel m(true);
        if (!m.until(FC::kAeOn, FC::kAeConverged, 30)) return 1;
        const auto d = m.run(FC::kAeOn, FC::kFlashOff, FC::kPrecaptureIdle, FC::kIntentStill);
        if (d.led || d.flashState != FC::kFlashReady) return 2;
    }
    {
        // Always flash: pre-flash until AE settles in the LED light, the still
        // frame is lit, then the LED goes off.
        FlashModel m(true);
        if (!m.until(FC::kAeAlwaysFlash, FC::kAeConverged, 30)) return 3;
        auto d = m.run(FC::kAeAlwaysFlash, FC::kFlashOff, FC::kPrecaptureStart);
        if (d.aeState != FC::kAePrecapture || d.led != FC::kFull || !d.event ||
            strcmp(d.event, "pre-flash on")) return 4;
        unsigned n = 1;
        while (d.aeState == FC::kAePrecapture && n < 100) {
            d = m.run(FC::kAeAlwaysFlash);
            ++n;
        }
        if (d.aeState != FC::kAeConverged || d.led != FC::kFull || !d.event ||
            strcmp(d.event, "pre-flash metered") || d.litFrames < FC::kLitFrames) return 5;
        *preflashFrames = n;
        for (int i = 0; i < 3; ++i) {
            d = m.run(FC::kAeAlwaysFlash);  // the app's 3A check and its capture request
            if (d.aeState != FC::kAeConverged || d.led != FC::kFull ||
                d.flashState != FC::kFlashFired) return 6;
        }
        d = m.run(FC::kAeAlwaysFlash, FC::kFlashOff, FC::kPrecaptureIdle, FC::kIntentStill);
        if (d.flashState != FC::kFlashFired || !d.lit || d.led != 0 || !d.event ||
            strcmp(d.event, "flash capture lit")) return 7;
        d = m.run(FC::kAeAlwaysFlash, FC::kFlashOff, FC::kPrecaptureCancel);
        if (d.led != 0) return 8;
    }
    {
        // Auto flash in the dark: FLASH_REQUIRED in preview, fires on capture.
        FlashModel m(true);
        m.ambientNeed = 6.0;
        if (!m.until(FC::kAeAutoFlash, FC::kAeFlashRequired, 30)) return 9;
        if (!m.fc.dark()) return 10;
        auto d = m.run(FC::kAeAutoFlash, FC::kFlashOff, FC::kPrecaptureStart);
        if (d.led != FC::kFull || d.aeState != FC::kAePrecapture) return 11;
        unsigned n = 0;
        while (d.aeState == FC::kAePrecapture && ++n < 100) d = m.run(FC::kAeAutoFlash);
        if (d.aeState != FC::kAeFlashRequired || d.led != FC::kFull) return 12;
        if (!m.fc.dark()) return 13;  // the lit scene must not clear "dark"
        d = m.run(FC::kAeAutoFlash, FC::kFlashOff, FC::kPrecaptureIdle, FC::kIntentStill);
        if (d.flashState != FC::kFlashFired || d.led != 0) return 14;
    }
    {
        // Auto flash in daylight: no LED, PRECAPTURE then CONVERGED.
        FlashModel m(true);
        if (!m.until(FC::kAeAutoFlash, FC::kAeConverged, 30)) return 15;
        auto d = m.run(FC::kAeAutoFlash, FC::kFlashOff, FC::kPrecaptureStart);
        if (d.led || (d.aeState != FC::kAeConverged && d.aeState != FC::kAePrecapture)) return 16;
        d = m.run(FC::kAeAutoFlash, FC::kFlashOff, FC::kPrecaptureIdle, FC::kIntentStill);
        if (d.led || d.flashState != FC::kFlashReady || d.aeState != FC::kAeConverged) return 17;
    }
    {
        // Darkness hysteresis: on above 4, off below 3.
        FlashModel m(true);
        m.ambientNeed = 5.0;
        m.until(FC::kAeAutoFlash, FC::kAeFlashRequired, 30);
        m.ambientNeed = 3.5;
        for (int i = 0; i < 20; ++i) m.run(FC::kAeAutoFlash);
        if (!m.fc.dark()) return 18;
        m.ambientNeed = 2.5;
        if (!m.until(FC::kAeAutoFlash, FC::kAeConverged, 30) || m.fc.dark()) return 19;
    }
    {
        // FLASH_MODE torch with AE on: LED on, frames FIRED once lit, off again.
        FlashModel m(true);
        auto d = m.run(FC::kAeOn, FC::kFlashTorch);
        if (d.led != FC::kFull || d.flashState == FC::kFlashFired) return 20;
        for (int i = 0; i < 3; ++i) d = m.run(FC::kAeOn, FC::kFlashTorch);
        if (d.flashState != FC::kFlashFired) return 21;
        d = m.run(FC::kAeOn, FC::kFlashOff);
        if (d.led != 0) return 22;
        // FLASH_MODE is ignored while AE owns the flash.
        d = m.run(FC::kAeAutoFlash, FC::kFlashTorch);
        if (d.led != 0) return 23;
    }
    {
        // Cancel during pre-flash; and an armed flash with no capture times out.
        FlashModel m(true);
        m.run(FC::kAeAlwaysFlash, FC::kFlashOff, FC::kPrecaptureStart);
        auto d = m.run(FC::kAeAlwaysFlash, FC::kFlashOff, FC::kPrecaptureCancel);
        if (d.led != 0) return 24;
        m.run(FC::kAeAlwaysFlash, FC::kFlashOff, FC::kPrecaptureStart);
        unsigned n = 0;
        do d = m.run(FC::kAeAlwaysFlash);
        while (d.led && ++n < 400);
        const double s = n * 0.0333;
        if (d.led || s < 4.0 || s > 6.5 || !d.event || strcmp(d.event, "flash disarmed (no capture)"))
            return 25;
    }
    {
        // AE that never settles: the pre-flash gives up after 2 s, still lit.
        FlashModel m(true);
        m.stableAfter = 100000;
        auto d = m.run(FC::kAeAlwaysFlash, FC::kFlashOff, FC::kPrecaptureStart);
        unsigned n = 0;
        while (d.aeState == FC::kAePrecapture && ++n < 200) d = m.run(FC::kAeAlwaysFlash);
        if (n * 0.0333 < 1.9 || n * 0.0333 > 2.2 || !d.event ||
            strcmp(d.event, "pre-flash timed out") || d.led != FC::kFull) return 26;
        d = m.run(FC::kAeAlwaysFlash, FC::kFlashOff, FC::kPrecaptureIdle, FC::kIntentStill);
        if (d.flashState != FC::kFlashFired) return 27;
    }
    {
        // A camera without the LED never drives it and reports UNAVAILABLE.
        FlashModel m(false);
        auto d = m.run(FC::kAeAlwaysFlash, FC::kFlashTorch, FC::kPrecaptureStart);
        for (int i = 0; i < 40; ++i) d = m.run(FC::kAeAlwaysFlash, FC::kFlashTorch);
        if (d.led || d.flashState != FC::kFlashUnavailable || d.aeState == FC::kAePrecapture)
            return 28;
    }
    return 0;
}

// TorchHub with a stand-in LED (the real one is not touched): status per
// camera, only changes sent, strength levels, sessions. 0 or the failed case.
inline int torchHubTest() {
    int ledValue = 0;
    bool ledOk = true;
    TorchHub hub([&](int v) {
        if (!ledOk) return false;
        ledValue = v;
        return true;
    });
    std::vector<std::pair<int, int>> sent;
    for (int id : {0, 2, 3}) hub.addCamera(id);
    hub.setNotify([&](int id, int s) { sent.emplace_back(id, s); });
    using P = std::vector<std::pair<int, int>>;
    const int on = TorchHub::kAvailableOn, off = TorchHub::kAvailableOff, na = TorchHub::kNotAvailable;
    // Off while off: nothing to tell (cameraserver turns every torch off at start).
    if (hub.setTorch(2, false, 1) != TorchHub::kOk || !sent.empty() || ledValue) return 1;
    // On through camera 0 at the default level: only camera 0 reports ON.
    if (hub.setTorch(0, true, hub.level()) != TorchHub::kOk || ledValue != 255) return 2;
    if (sent != P{{0, on}} || hub.status(2) != off) return 3;
    sent.clear();
    // Level 2 through camera 0 again: brighter/dimmer, no status change.
    if (hub.setTorch(0, true, 2) != TorchHub::kOk || ledValue != 102 || hub.level() != 2 || !sent.empty())
        return 4;
    // Camera 2 takes it over: 0 goes OFF, 2 goes ON.
    if (hub.setTorch(2, true, 9) != TorchHub::kOk || ledValue != 255 || hub.level() != 5) return 5;
    if (sent != P{{0, off}, {2, on}}) return 6;
    sent.clear();
    // Off through another camera: LED off, the owner reports OFF, level back to default.
    if (hub.setTorch(3, false, 1) != TorchHub::kOk || ledValue || hub.level() != TorchHub::kDefaultLevel)
        return 7;
    if (sent != P{{2, off}}) return 8;
    sent.clear();
    // A session while the torch is on: LED off, every torch NOT_AVAILABLE, no torch until closed.
    hub.setTorch(0, true, 3);
    sent.clear();
    hub.sessionOpened();
    if (ledValue || sent != P{{0, na}, {2, na}, {3, na}}) return 9;
    if (hub.setTorch(0, true, 5) != TorchHub::kInUse || ledValue) return 10;
    hub.sessionOpened();  // a second rear session
    hub.sessionClosed();
    if (hub.status(0) != na) return 11;
    sent.clear();
    hub.sessionClosed();
    if (sent != P{{0, off}, {2, off}, {3, off}} || hub.level() != TorchHub::kDefaultLevel) return 12;
    sent.clear();
    // A failed LED write changes nothing.
    ledOk = false;
    if (hub.setTorch(0, true, 5) != TorchHub::kFailed || !sent.empty() || hub.status(0) != off) return 13;
    // Brightness per level: 120..600 mA in 5 steps.
    for (int l = 1; l <= TorchHub::kLevels; ++l)
        if (TorchHub::brightness(l) != l * 51) return 14;
    return 0;
}
}  // namespace camss
