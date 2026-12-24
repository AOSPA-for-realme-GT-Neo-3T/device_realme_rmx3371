/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <linux/qrtr.h>

#include <android-base/chrono_utils.h>

#include "QmiMessage.h"

namespace rmx3371 {

/*
 * The location service of the modem (QMI service 16, "LOC") over QRTR.
 *
 * One thread owns the connection. It finds the service, sets it up, and does so again when the modem
 * was restarted or when the connection went silent. A running session survives that.
 */
class LocService {
  public:
    // All calls come from the thread of the connection
    class Listener {
      public:
        virtual ~Listener() = default;
        virtual void onPosition(const QmiMessage& message) = 0;
        virtual void onSatellites(const QmiMessage& message) = 0;
        virtual void onNmea(const std::string& sentence) = 0;
        virtual void onEngine(bool on) = 0;
        virtual void onTimeWanted() = 0;
        virtual void onPositionWanted() = 0;
        virtual void onOrbitsWanted() = 0;
    };

    explicit LocService(Listener& listener) : mListener(listener) {}

    void run();  // starts the thread

    void startSession(uint32_t intervalMs, bool single);
    void stopSession();
    void injectTime(int64_t utcMs, uint32_t uncertaintyMs);
    void injectPosition(double latitude, double longitude, float accuracyMeters, int64_t utcMs);
    void injectOrbits(std::vector<uint8_t> data);  // XTRA file
    void deleteAssistanceData();

    // The interface of the modem; numbers as in Qualcomm's location_service_v02.h
    enum Id : uint16_t {
        kRegisterEvents = 0x21,
        kStart = 0x22,
        kStop = 0x23,
        kPositionReport = 0x24,
        kSatelliteReport = 0x25,
        kNmea = 0x26,
        kTimeWanted = 0x28,
        kOrbitsWanted = 0x29,
        kPositionWanted = 0x2a,
        kEngineState = 0x2b,
        kInjectOrbits = 0xa7,  // the modem refuses the older 0x35
        kInjectTime = 0x38,
        kInjectPosition = 0x39,
        kSetEngineLock = 0x3a,
        kSetNmeaTypes = 0x3e,
        kDeleteAssistanceData = 0x44,
        kSetOperationMode = 0x4a,
    };

  private:
    using Clock = std::chrono::steady_clock;
    struct Pending {
        uint16_t id;
        Clock::time_point since;
    };
    struct Upload {  // of mOrbits
        uint16_t parts;
        uint16_t next;  // counted from 1
    };

    bool open();
    void close();
    void receive();
    bool silent(Clock::time_point now);
    int waitingTime();  // for poll()
    void repeat();
    void handleControl(const qrtr_ctrl_pkt& packet);
    void handleMessage(const QmiMessage& message);
    void handleResponse(const QmiMessage& message);

    // With mLock held
    void setup();
    void sendSetting(uint16_t id);
    void sendStart();
    void startUpload();
    void sendOrbits();
    bool send(const QmiMessage& message);
    void wake();

    Listener& mListener;
    std::thread mThread;

    std::mutex mLock;
    int mSocket = -1;
    int mWake = -1;  // eventfd: something was sent, look after the answer
    std::optional<sockaddr_qrtr> mServer;
    uint16_t mTransaction = 0;
    std::map<uint16_t, Pending> mPending;
    Clock::time_point mLastMessage;
    std::optional<Clock::time_point> mStartAgain;
    std::set<uint16_t> mRepeat;  // refused messages
    std::optional<Clock::time_point> mRepeatAt;
    int mRepeats = 0;
    bool mReady = false;     // the receiver is unlocked
    bool mActive = false;    // Android wants positions
    bool mFinished = false;  // single position delivered
    bool mSingle = false;
    uint32_t mIntervalMs = 1000;
    std::vector<uint8_t> mOrbits;  // the last ones, for a modem that starts again
    android::base::boot_clock::time_point mOrbitsSince;
    std::optional<Upload> mUpload;
};

}  // namespace rmx3371
