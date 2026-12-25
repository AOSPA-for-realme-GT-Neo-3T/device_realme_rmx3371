/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "gnss-hal"

#include "Gnss.h"

#include <algorithm>
#include <cmath>
#include <optional>

#include <time.h>

#include <android-base/logging.h>

namespace spartan {

namespace {

using ndk::ScopedAStatus;

ScopedAStatus unsupported() {
    return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

int64_t now(clockid_t clock) {
    timespec t;
    clock_gettime(clock, &t);
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}

// Satellite systems of the modem
enum System : uint32_t {
    kGps = 1, kGalileo = 2, kSbas = 3, kCompass = 4, kGlonass = 5, kBeidou = 6, kQzss = 7, kNavic = 8,
};

struct Satellite {
    GnssConstellationType constellation;
    int32_t svid;         // Android's number
    uint16_t usedNumber;  // number in the list of satellites used for a position
};

// The modem numbers BeiDou from 201 and Galileo from 301. GLONASS has its slot here, but 65 and up
// in the list of the used ones.
std::optional<Satellite> satellite(uint32_t system, uint16_t number) {
    int32_t n = number;
    switch (system) {
        case kGps:
            return Satellite{GnssConstellationType::GPS, n, number};
        case kGalileo:
            return Satellite{GnssConstellationType::GALILEO, n > 300 ? n - 300 : n, number};
        case kSbas:
            return Satellite{GnssConstellationType::SBAS, n < 65 ? n + 87 : n, number};
        case kGlonass:
            if (n > 64) n -= 64;
            return Satellite{GnssConstellationType::GLONASS, n, static_cast<uint16_t>(n + 64)};
        case kCompass:
        case kBeidou:
            return Satellite{GnssConstellationType::BEIDOU, n > 200 ? n - 200 : n, number};
        case kQzss:
            return Satellite{GnssConstellationType::QZSS, n, number};
        case kNavic:
            return Satellite{GnssConstellationType::IRNSS, n > 400 ? n - 400 : n, number};
        default:
            return std::nullopt;
    }
}

// Carrier frequency in Hz for a signal type of the modem. GLONASS satellites have a channel each.
std::optional<int64_t> frequency(uint64_t signal, uint32_t system, int channel) {
    constexpr int64_t kL1 = 1575420000, kL2 = 1227600000, kL5 = 1176450000;
    constexpr int64_t kB1 = 1561098000, kB2 = 1207140000;
    if (system == kSbas) return kL1;
    switch (signal) {
        case 1 << 0:   // GPS L1 C/A
        case 1 << 1:   // GPS L1C
        case 1 << 6:   // Galileo E1
        case 1 << 10:  // BeiDou B1C
        case 1 << 13:  // QZSS L1 C/A
        case 1 << 14:  // QZSS L1S
            return kL1;
        case 1 << 2:   // GPS L2C
        case 1 << 15:  // QZSS L2C
            return kL2;
        case 1 << 3:   // GPS L5
        case 1 << 7:   // Galileo E5a
        case 1 << 12:  // BeiDou B2a
        case 1 << 16:  // QZSS L5
        case 1 << 18:  // NavIC L5
        case 1 << 19:  // BeiDou B2a, Q
            return kL5;
        case 1 << 4:
            return 1602000000LL + channel * 562500;
        case 1 << 5:
            return 1246000000LL + channel * 437500;
        case 1 << 8:   // Galileo E5b
        case 1 << 11:  // BeiDou B2I
            return kB2;
        case 1 << 9:  // BeiDou B1I
            return kB1;
        default:
            return std::nullopt;
    }
}

}  // namespace

ScopedAStatus GnssPsds::injectPsdsData(PsdsType type, const std::vector<uint8_t>& data) {
    if (type != PsdsType::LONG_TERM) return unsupported();
    if (data.empty()) return ScopedAStatus::fromServiceSpecificError(IGnss::ERROR_INVALID_ARGUMENT);
    mLoc.injectOrbits(data);
    return ScopedAStatus::ok();
}

ScopedAStatus GnssPsds::setCallback(const std::shared_ptr<IGnssPsdsCallback>& callback) {
    bool wanted;
    {
        std::lock_guard lock(mLock);
        mCallback = callback;
        wanted = mWanted;
        mWanted = false;
    }
    if (wanted) requestDownload();
    return ScopedAStatus::ok();
}

void GnssPsds::requestDownload() {
    std::shared_ptr<IGnssPsdsCallback> callback;
    {
        std::lock_guard lock(mLock);
        callback = mCallback;
        if (!callback) mWanted = true;
    }
    if (callback) callback->downloadRequestCb(PsdsType::LONG_TERM);
}

Gnss::Gnss()
    : mLoc(*this),
      mPsds(ndk::SharedRefBase::make<GnssPsds>(mLoc)),
      mDeath(AIBinder_DeathRecipient_new([](void* self) { static_cast<Gnss*>(self)->clientDied(); })) {
    mLoc.run();
}

std::shared_ptr<IGnssCallback> Gnss::callback() {
    std::lock_guard lock(mLock);
    return mCallback;
}

ScopedAStatus Gnss::setCallback(const std::shared_ptr<IGnssCallback>& callback) {
    if (!callback) return ScopedAStatus::fromServiceSpecificError(ERROR_INVALID_ARGUMENT);
    {
        std::lock_guard lock(mLock);
        mCallback = callback;
    }
    AIBinder_linkToDeath(callback->asBinder().get(), mDeath.get(), this);

    callback->gnssSetCapabilitiesCb(IGnssCallback::CAPABILITY_SCHEDULING |
                                    IGnssCallback::CAPABILITY_SINGLE_SHOT);
    IGnssCallback::GnssSystemInfo info;
    info.yearOfHw = 2020;
    info.name = "Qualcomm SDX55, QMI location service";
    callback->gnssSetSystemInfoCb(info);

    struct {
        GnssConstellationType constellation;
        double frequency;
        const char* code;
    } const signals[] = {
            {GnssConstellationType::GPS, 1575.42e6, "C"},
            {GnssConstellationType::GPS, 1176.45e6, "Q"},
            {GnssConstellationType::GLONASS, 1602.0e6, "C"},
            {GnssConstellationType::GALILEO, 1575.42e6, "C"},
            {GnssConstellationType::GALILEO, 1176.45e6, "Q"},
            {GnssConstellationType::BEIDOU, 1561.098e6, "I"},
            {GnssConstellationType::QZSS, 1575.42e6, "C"},
            {GnssConstellationType::SBAS, 1575.42e6, "C"},
    };
    std::vector<GnssSignalType> types;
    for (const auto& s : signals) {
        GnssSignalType type;
        type.constellation = s.constellation;
        type.carrierFrequencyHz = s.frequency;
        type.codeType = s.code;
        types.push_back(type);
    }
    callback->gnssSetSignalTypeCapabilitiesCb(types);
    return ScopedAStatus::ok();
}

void Gnss::clientDied() {
    LOG(WARNING) << "Android's location service is gone";
    close();
}

ScopedAStatus Gnss::close() {
    stop();
    std::lock_guard lock(mLock);
    mCallback.reset();
    mWantSatellites = mWantNmea = false;
    return ScopedAStatus::ok();
}

ScopedAStatus Gnss::start() {
    auto callback = this->callback();
    if (!callback) return ScopedAStatus::fromServiceSpecificError(ERROR_GENERIC);
    uint32_t interval;
    bool single, first;
    {
        std::lock_guard lock(mLock);
        first = !mStarted;
        mStarted = true;
        mUsed.clear();
        interval = mIntervalMs;
        single = mSingle;
    }
    // The reports of the modem don't wake the phone up
    if (first) callback->gnssAcquireWakelockCb();
    mLoc.startSession(interval, single);
    callback->gnssStatusCb(IGnssCallback::GnssStatusValue::SESSION_BEGIN);
    return ScopedAStatus::ok();
}

ScopedAStatus Gnss::stop() {
    std::shared_ptr<IGnssCallback> callback;
    {
        std::lock_guard lock(mLock);
        if (!mStarted) return ScopedAStatus::ok();
        mStarted = false;
        mUsed.clear();
        callback = mCallback;
    }
    mLoc.stopSession();
    if (callback) {
        callback->gnssStatusCb(IGnssCallback::GnssStatusValue::SESSION_END);
        callback->gnssReleaseWakelockCb();
    }
    return ScopedAStatus::ok();
}

ScopedAStatus Gnss::startSvStatus() {
    std::lock_guard lock(mLock);
    mWantSatellites = true;
    return ScopedAStatus::ok();
}

ScopedAStatus Gnss::stopSvStatus() {
    std::lock_guard lock(mLock);
    mWantSatellites = false;
    return ScopedAStatus::ok();
}

ScopedAStatus Gnss::startNmea() {
    std::lock_guard lock(mLock);
    mWantNmea = true;
    return ScopedAStatus::ok();
}

ScopedAStatus Gnss::stopNmea() {
    std::lock_guard lock(mLock);
    mWantNmea = false;
    return ScopedAStatus::ok();
}

ScopedAStatus Gnss::setPositionMode(const PositionModeOptions& options) {
    bool restart;
    uint32_t interval = std::max(options.minIntervalMs, 1000);  // the modem's rate
    bool single = options.recurrence == GnssPositionRecurrence::RECURRENCE_SINGLE;
    {
        std::lock_guard lock(mLock);
        restart = mStarted && (interval != mIntervalMs || single != mSingle);
        mIntervalMs = interval;
        mSingle = single;
    }
    if (restart) mLoc.startSession(interval, single);
    return ScopedAStatus::ok();
}

ScopedAStatus Gnss::injectTime(int64_t timeMs, int64_t timeReferenceMs, int32_t uncertaintyMs) {
    // timeMs was right at timeReferenceMs since the start of the phone
    int64_t age = now(CLOCK_BOOTTIME) / 1000000 - timeReferenceMs;
    mLoc.injectTime(timeMs + age, std::max(uncertaintyMs, 1));
    return ScopedAStatus::ok();
}

ScopedAStatus Gnss::injectLocation(const GnssLocation& location) {
    constexpr int kNeeded = GnssLocation::HAS_LAT_LONG | GnssLocation::HAS_HORIZONTAL_ACCURACY;
    if ((location.gnssLocationFlags & kNeeded) != kNeeded) {
        return ScopedAStatus::fromServiceSpecificError(ERROR_INVALID_ARGUMENT);
    }
    mLoc.injectPosition(location.latitudeDegrees, location.longitudeDegrees,
                        location.horizontalAccuracyMeters, location.timestampMillis);
    return ScopedAStatus::ok();
}

ScopedAStatus Gnss::injectBestLocation(const GnssLocation& location) {
    return injectLocation(location);
}

ScopedAStatus Gnss::deleteAidingData(GnssAidingData flags) {
    if (flags == GnssAidingData::ALL) mLoc.deleteAssistanceData();
    return ScopedAStatus::ok();
}

ScopedAStatus Gnss::getExtensionPsds(std::shared_ptr<IGnssPsds>* psds) {
    *psds = mPsds;
    return ScopedAStatus::ok();
}

void Gnss::onPosition(const QmiMessage& m) {
    auto latitude = m.get<double>(0x10), longitude = m.get<double>(0x11);
    if (m.get<uint32_t>(0x01) != 0u || !latitude || !longitude) {
        std::lock_guard lock(mLock);
        mUsed.clear();
        return;
    }

    GnssLocation l = {};
    l.gnssLocationFlags = GnssLocation::HAS_LAT_LONG;
    l.latitudeDegrees = *latitude;
    l.longitudeDegrees = *longitude;
    auto set = [&](uint8_t type, int flag, double& value) {
        if (auto v = m.get<float>(type); v && std::isfinite(*v)) {
            value = *v;
            l.gnssLocationFlags |= flag;
        }
    };
    set(0x12, GnssLocation::HAS_HORIZONTAL_ACCURACY, l.horizontalAccuracyMeters);
    set(0x1a, GnssLocation::HAS_ALTITUDE, l.altitudeMeters);  // above the ellipsoid, as Android wants
    set(0x1c, GnssLocation::HAS_VERTICAL_ACCURACY, l.verticalAccuracyMeters);
    set(0x18, GnssLocation::HAS_SPEED, l.speedMetersPerSec);
    set(0x19, GnssLocation::HAS_SPEED_ACCURACY, l.speedAccuracyMetersPerSecond);
    set(0x20, GnssLocation::HAS_BEARING, l.bearingDegrees);
    set(0x21, GnssLocation::HAS_BEARING_ACCURACY, l.bearingAccuracyDegrees);
    if (auto utc = m.get<uint64_t>(0x25)) {
        l.timestampMillis = *utc;
    } else {
        l.timestampMillis = now(CLOCK_REALTIME) / 1000000;
    }
    l.elapsedRealtime.flags =
            ElapsedRealtime::HAS_TIMESTAMP_NS | ElapsedRealtime::HAS_TIME_UNCERTAINTY_NS;
    l.elapsedRealtime.timestampNs = now(CLOCK_BOOTTIME);
    l.elapsedRealtime.timeUncertaintyNs = 200e6;

    std::set<uint16_t> used;
    if (const auto* list = m.field(0x2c); list && !list->empty()) {
        for (size_t i = 0; i < (*list)[0]; i++) {
            if (auto number = QmiMessage::at<uint16_t>(*list, 1 + 2 * i)) used.insert(*number);
        }
    }

    std::shared_ptr<IGnssCallback> callback;
    {
        std::lock_guard lock(mLock);
        if (!mStarted) return;  // a late report
        mUsed = std::move(used);
        callback = mCallback;
    }
    if (callback) callback->gnssLocationCb(l);
}

/*
 * 0x11: number of entries, then 29 bytes each:
 *   0 valid fields, 4 system, 8 number (2 bytes), 10 health, 11 status, 15 orbit data (bit 0
 *   ephemeris, bit 1 almanac), 16 elevation, 20 azimuth, 24 C/N0, 28 GLONASS channel + 8
 * 0x12: signal type, 8 bytes per entry    0x13: loss before the receiver in dB, 4 bytes per entry
 */
void Gnss::onSatellites(const QmiMessage& m) {
    std::shared_ptr<IGnssCallback> callback;
    std::set<uint16_t> used;
    {
        std::lock_guard lock(mLock);
        if (!mStarted || !mWantSatellites) return;
        callback = mCallback;
        used = mUsed;
    }
    const auto* list = m.field(0x11);
    if (!callback || !list || list->empty()) return;
    const auto* signals = m.field(0x12);
    const auto* losses = m.field(0x13);

    constexpr size_t kEntry = 29;
    constexpr uint32_t kElevationAndAzimuth = 0x20 | 0x40;
    constexpr uint32_t kTracking = 3;
    std::vector<IGnssCallback::GnssSvInfo> infos;
    for (size_t i = 0; i < (*list)[0] && 1 + (i + 1) * kEntry <= list->size(); i++) {
        size_t o = 1 + i * kEntry;
        uint32_t system = *QmiMessage::at<uint32_t>(*list, o + 4);
        uint16_t number = *QmiMessage::at<uint16_t>(*list, o + 8);
        auto s = satellite(system, number);
        if (!s || number == 0) continue;

        IGnssCallback::GnssSvInfo info = {};
        info.svid = s->svid;
        info.constellation = s->constellation;
        if (*QmiMessage::at<uint32_t>(*list, o + 11) == kTracking) {
            float loss = losses ? QmiMessage::at<float>(*losses, 1 + 4 * i).value_or(0) : 0;
            info.cN0Dbhz = *QmiMessage::at<float>(*list, o + 24);
            info.basebandCN0DbHz = std::max(info.cN0Dbhz - loss, 0.0f);
        }
        if (*QmiMessage::at<uint32_t>(*list, o) & kElevationAndAzimuth) {
            info.elevationDegrees = *QmiMessage::at<float>(*list, o + 16);
            info.azimuthDegrees = *QmiMessage::at<float>(*list, o + 20);
        }
        uint8_t orbit = (*list)[o + 15];
        int flags = 0;
        if (orbit & 1) flags |= static_cast<int>(IGnssCallback::GnssSvFlags::HAS_EPHEMERIS_DATA);
        if (orbit & 2) flags |= static_cast<int>(IGnssCallback::GnssSvFlags::HAS_ALMANAC_DATA);
        if (info.cN0Dbhz > 0 && used.contains(s->usedNumber)) {
            flags |= static_cast<int>(IGnssCallback::GnssSvFlags::USED_IN_FIX);
        }
        uint64_t signal = signals ? QmiMessage::at<uint64_t>(*signals, 1 + 8 * i).value_or(0) : 0;
        if (auto hz = frequency(signal, system, (*list)[o + 28] - 8)) {
            info.carrierFrequencyHz = *hz;
            flags |= static_cast<int>(IGnssCallback::GnssSvFlags::HAS_CARRIER_FREQUENCY);
        }
        info.svFlag = flags;
        infos.push_back(info);
    }
    callback->gnssSvStatusCb(infos);
}

void Gnss::onNmea(const std::string& sentence) {
    std::shared_ptr<IGnssCallback> callback;
    {
        std::lock_guard lock(mLock);
        if (!mStarted || !mWantNmea) return;
        callback = mCallback;
    }
    if (callback) callback->gnssNmeaCb(now(CLOCK_REALTIME) / 1000000, sentence);
}

void Gnss::onEngine(bool on) {
    using Status = IGnssCallback::GnssStatusValue;
    if (auto callback = this->callback()) {
        callback->gnssStatusCb(on ? Status::ENGINE_ON : Status::ENGINE_OFF);
    }
}

void Gnss::onTimeWanted() {
    if (auto callback = this->callback()) callback->gnssRequestTimeCb();
}

void Gnss::onPositionWanted() {
    // A position of the network is enough, no emergency
    if (auto callback = this->callback()) callback->gnssRequestLocationCb(true, false);
}

void Gnss::onOrbitsWanted() {
    mPsds->requestDownload();
}

ScopedAStatus Gnss::getExtensionGnssConfiguration(std::shared_ptr<IGnssConfiguration>*) {
    return unsupported();
}
ScopedAStatus Gnss::getExtensionGnssMeasurement(std::shared_ptr<IGnssMeasurementInterface>*) {
    return unsupported();
}
ScopedAStatus Gnss::getExtensionGnssPowerIndication(std::shared_ptr<IGnssPowerIndication>*) {
    return unsupported();
}
ScopedAStatus Gnss::getExtensionGnssBatching(std::shared_ptr<IGnssBatching>*) {
    return unsupported();
}
ScopedAStatus Gnss::getExtensionGnssGeofence(std::shared_ptr<IGnssGeofence>*) {
    return unsupported();
}
ScopedAStatus Gnss::getExtensionGnssNavigationMessage(
        std::shared_ptr<IGnssNavigationMessageInterface>*) {
    return unsupported();
}
ScopedAStatus Gnss::getExtensionAGnss(std::shared_ptr<IAGnss>*) {
    return unsupported();
}
ScopedAStatus Gnss::getExtensionAGnssRil(std::shared_ptr<IAGnssRil>*) {
    return unsupported();
}
ScopedAStatus Gnss::getExtensionGnssDebug(std::shared_ptr<IGnssDebug>*) {
    return unsupported();
}
ScopedAStatus Gnss::getExtensionGnssVisibilityControl(
        std::shared_ptr<visibility_control::IGnssVisibilityControl>*) {
    return unsupported();
}
ScopedAStatus Gnss::getExtensionGnssAntennaInfo(std::shared_ptr<IGnssAntennaInfo>*) {
    return unsupported();
}
ScopedAStatus Gnss::getExtensionMeasurementCorrections(
        std::shared_ptr<measurement_corrections::IMeasurementCorrectionsInterface>*) {
    return unsupported();
}

}  // namespace spartan
