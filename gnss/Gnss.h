/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include <aidl/android/hardware/gnss/BnGnss.h>
#include <aidl/android/hardware/gnss/BnGnssPsds.h>

#include "LocService.h"

namespace spartan {

using namespace aidl::android::hardware::gnss;

// Orbit data ("PSDS", Qualcomm calls it XTRA): Android downloads it, the modem gets it. With it the
// first position takes seconds instead of up to a minute.
class GnssPsds : public BnGnssPsds {
  public:
    explicit GnssPsds(LocService& loc) : mLoc(loc) {}

    ndk::ScopedAStatus injectPsdsData(PsdsType type, const std::vector<uint8_t>& data) override;
    ndk::ScopedAStatus setCallback(const std::shared_ptr<IGnssPsdsCallback>& callback) override;

    void requestDownload();

  private:
    LocService& mLoc;
    std::mutex mLock;
    std::shared_ptr<IGnssPsdsCallback> mCallback;
    bool mWanted = false;  // asked for before Android was ready
};

class Gnss : public BnGnss, private LocService::Listener {
  public:
    Gnss();

    ndk::ScopedAStatus setCallback(const std::shared_ptr<IGnssCallback>& callback) override;
    ndk::ScopedAStatus close() override;
    ndk::ScopedAStatus start() override;
    ndk::ScopedAStatus stop() override;
    ndk::ScopedAStatus startSvStatus() override;
    ndk::ScopedAStatus stopSvStatus() override;
    ndk::ScopedAStatus startNmea() override;
    ndk::ScopedAStatus stopNmea() override;
    ndk::ScopedAStatus setPositionMode(const PositionModeOptions& options) override;
    ndk::ScopedAStatus injectTime(int64_t timeMs, int64_t timeReferenceMs,
                                  int32_t uncertaintyMs) override;
    ndk::ScopedAStatus injectLocation(const GnssLocation& location) override;
    ndk::ScopedAStatus injectBestLocation(const GnssLocation& location) override;
    ndk::ScopedAStatus deleteAidingData(GnssAidingData flags) override;
    ndk::ScopedAStatus getExtensionPsds(std::shared_ptr<IGnssPsds>* psds) override;

    // Not offered
    ndk::ScopedAStatus getExtensionGnssConfiguration(
            std::shared_ptr<IGnssConfiguration>*) override;
    ndk::ScopedAStatus getExtensionGnssMeasurement(
            std::shared_ptr<IGnssMeasurementInterface>*) override;
    ndk::ScopedAStatus getExtensionGnssPowerIndication(
            std::shared_ptr<IGnssPowerIndication>*) override;
    ndk::ScopedAStatus getExtensionGnssBatching(std::shared_ptr<IGnssBatching>*) override;
    ndk::ScopedAStatus getExtensionGnssGeofence(std::shared_ptr<IGnssGeofence>*) override;
    ndk::ScopedAStatus getExtensionGnssNavigationMessage(
            std::shared_ptr<IGnssNavigationMessageInterface>*) override;
    ndk::ScopedAStatus getExtensionAGnss(std::shared_ptr<IAGnss>*) override;
    ndk::ScopedAStatus getExtensionAGnssRil(std::shared_ptr<IAGnssRil>*) override;
    ndk::ScopedAStatus getExtensionGnssDebug(std::shared_ptr<IGnssDebug>*) override;
    ndk::ScopedAStatus getExtensionGnssVisibilityControl(
            std::shared_ptr<visibility_control::IGnssVisibilityControl>*) override;
    ndk::ScopedAStatus getExtensionGnssAntennaInfo(std::shared_ptr<IGnssAntennaInfo>*) override;
    ndk::ScopedAStatus getExtensionMeasurementCorrections(
            std::shared_ptr<measurement_corrections::IMeasurementCorrectionsInterface>*) override;

  private:
    // LocService::Listener, on the thread of the connection
    void onPosition(const QmiMessage& message) override;
    void onSatellites(const QmiMessage& message) override;
    void onNmea(const std::string& sentence) override;
    void onEngine(bool on) override;
    void onTimeWanted() override;
    void onPositionWanted() override;
    void onOrbitsWanted() override;

    std::shared_ptr<IGnssCallback> callback();
    void clientDied();

    LocService mLoc;
    std::shared_ptr<GnssPsds> mPsds;
    ndk::ScopedAIBinder_DeathRecipient mDeath;

    std::mutex mLock;
    std::shared_ptr<IGnssCallback> mCallback;
    bool mStarted = false;
    bool mWantSatellites = false;
    bool mWantNmea = false;
    bool mSingle = false;
    uint32_t mIntervalMs = 1000;
    std::set<uint16_t> mUsed;  // satellites of the last position, numbers of the modem
};

}  // namespace spartan
