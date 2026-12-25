/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "gnss-loc"

#include "LocService.h"

#include <algorithm>

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <android-base/logging.h>

namespace spartan {

namespace {

using namespace std::chrono_literals;

constexpr uint32_t kLocationService = 16;
constexpr uint8_t kSession = 1;
constexpr uint8_t kResult = 0x02;  // in every response: result and error, 2 bytes each

constexpr uint64_t kEvents = 1 << 0     // position
                             | 1 << 1   // satellites
                             | 1 << 2   // NMEA
                             | 1 << 4   // the modem wants the time
                             | 1 << 5   // ... orbit data
                             | 1 << 6   // ... a rough position
                             | 1 << 7;  // engine on or off

// GGA, RMC, GSV, GSA, VTG; GLONASS GSV, combined GSA, Galileo GSV and GSA, BeiDou GSA and GSV
constexpr uint32_t kNmeaTypes = 0x1f | 0x80 | 0x100 | 0x800 | 0x1000 | 0x8000 | 0x10000;

constexpr uint32_t kLockNone = 1;
constexpr uint32_t kModeStandalone = 4;
constexpr uint32_t kPeriodic = 1, kSingle = 2;
constexpr uint32_t kAccuracyHigh = 3;
constexpr uint32_t kIntermediateOff = 2;
constexpr uint32_t kReliabilityMedium = 3;
constexpr size_t kOrbitPartSize = 1024;

constexpr auto kAnswerTime = 4s;    // every request is answered within some milliseconds
constexpr auto kReportTime = 12s;   // a running session reports satellites every second ...
constexpr auto kLongInterval = 5s;  // ... unless positions are wanted rarely
constexpr auto kStartAgain = 3s;
constexpr auto kOrbitsValid = 72h;
constexpr auto kRepeatTime = 2s;
constexpr int kRepeats = 5;

}  // namespace

void LocService::run() {
    mWake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    mThread = std::thread([this] {
        pthread_setname_np(pthread_self(), "gnss-loc");
        for (;;) {
            if (open()) receive();
            close();
            std::this_thread::sleep_for(1s);
        }
    });
}

bool LocService::open() {
    std::lock_guard lock(mLock);
    mSocket = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (mSocket < 0) {
        PLOG(ERROR) << "no QRTR socket";
        return false;
    }

    // The name server of the kernel tells about every location service, now and later
    sockaddr_qrtr address = {};
    socklen_t size = sizeof(address);
    if (getsockname(mSocket, reinterpret_cast<sockaddr*>(&address), &size) < 0) {
        PLOG(ERROR) << "no QRTR address";
        return false;
    }
    address.sq_port = QRTR_PORT_CTRL;
    qrtr_ctrl_pkt packet = {};
    packet.cmd = QRTR_TYPE_NEW_LOOKUP;
    packet.server.service = kLocationService;
    if (sendto(mSocket, &packet, sizeof(packet), 0, reinterpret_cast<sockaddr*>(&address),
               sizeof(address)) < 0) {
        PLOG(ERROR) << "cannot look for the location service";
        return false;
    }
    mLastMessage = Clock::now();
    return true;
}

void LocService::close() {
    std::lock_guard lock(mLock);
    if (mSocket >= 0) ::close(mSocket);
    mSocket = -1;
    mServer.reset();
    mReady = false;
    mPending.clear();
    mStartAgain.reset();
    mRepeatAt.reset();
    mUpload.reset();
}

// Only look at the clock while something is going on
int LocService::waitingTime() {
    std::lock_guard lock(mLock);
    return mPending.empty() && !(mActive && !mFinished) && !mRepeatAt ? -1 : 1000;
}

void LocService::wake() {
    uint64_t one = 1;
    TEMP_FAILURE_RETRY(write(mWake, &one, sizeof(one)));
}

void LocService::receive() {
    std::vector<uint8_t> buffer(16384);
    int fd = mSocket;  // only this thread changes it

    for (;;) {
        pollfd p[] = {{.fd = fd, .events = POLLIN}, {.fd = mWake, .events = POLLIN}};
        if (TEMP_FAILURE_RETRY(poll(p, 2, waitingTime())) < 0) return;
        if (p[1].revents) {
            uint64_t count;
            TEMP_FAILURE_RETRY(read(mWake, &count, sizeof(count)));
        }
        if (silent(Clock::now())) return;
        repeat();
        if (!p[0].revents) continue;

        sockaddr_qrtr from = {};
        socklen_t size = sizeof(from);
        ssize_t n = TEMP_FAILURE_RETRY(recvfrom(fd, buffer.data(), buffer.size(), 0,
                                                reinterpret_cast<sockaddr*>(&from), &size));
        if (n < 0) {
            PLOG(WARNING) << "connection lost";
            return;
        }
        if (from.sq_port == QRTR_PORT_CTRL) {
            qrtr_ctrl_pkt packet;
            if (static_cast<size_t>(n) < sizeof(packet)) continue;
            memcpy(&packet, buffer.data(), sizeof(packet));
            handleControl(packet);
        } else if (auto message = QmiMessage::parse(buffer.data(), n)) {
            handleMessage(*message);
        }
    }
}

/*
 * The modem can stop sending to a port for good: after a few messages it waits for the permission to go
 * on, and that one gets lost when the channel to the modem is full. A new port helps.
 */
bool LocService::silent(Clock::time_point now) {
    std::lock_guard lock(mLock);
    if (!mServer) return false;
    if (mStartAgain && now >= *mStartAgain) {
        mStartAgain.reset();
        if (mActive) sendStart();
    }
    for (const auto& [transaction, pending] : mPending) {
        if (now - pending.since > kAnswerTime) {
            LOG(WARNING) << "no answer to message " << std::hex << pending.id << ", connecting again";
            return true;
        }
    }
    Clock::duration limit = kReportTime;
    std::chrono::milliseconds interval(mIntervalMs);
    if (interval > kLongInterval) limit += 2 * interval;
    if (mActive && !mFinished && !mStartAgain && now - mLastMessage > limit) {
        LOG(WARNING) << "session without reports, connecting again";
        return true;
    }
    return false;
}

// A modem that has just started refuses some messages for a moment
void LocService::repeat() {
    std::set<uint16_t> ids;
    {
        std::lock_guard lock(mLock);
        if (!mRepeatAt || Clock::now() < *mRepeatAt) return;
        mRepeatAt.reset();
        ids.swap(mRepeat);
        for (uint16_t id : ids) sendSetting(id);
    }
    // Android has them. With both the first fix takes seconds instead of a minute.
    if (ids.count(kInjectTime)) mListener.onTimeWanted();
    if (ids.count(kInjectPosition)) mListener.onPositionWanted();
}

void LocService::handleControl(const qrtr_ctrl_pkt& packet) {
    std::lock_guard lock(mLock);
    if (packet.server.service != kLocationService) return;  // also the end of the list
    if (packet.cmd == QRTR_TYPE_NEW_SERVER) {
        mServer = sockaddr_qrtr{.sq_family = AF_QIPCRTR,
                                .sq_node = packet.server.node,
                                .sq_port = packet.server.port};
        LOG(INFO) << "location service at node " << packet.server.node << " port "
                  << packet.server.port;
        setup();
    } else if (packet.cmd == QRTR_TYPE_DEL_SERVER) {
        LOG(INFO) << "location service is gone";
        mServer.reset();
        mReady = false;
        mPending.clear();
        mStartAgain.reset();
        mUpload.reset();
        mRepeatAt.reset();
    }
}

void LocService::setup() {
    mReady = false;
    mPending.clear();
    mUpload.reset();
    mRepeat.clear();
    mRepeatAt.reset();
    mRepeats = 0;
    for (uint16_t id : {kRegisterEvents, kSetEngineLock, kSetOperationMode, kSetNmeaTypes}) {
        sendSetting(id);
    }
    mLastMessage = Clock::now();
}

void LocService::sendSetting(uint16_t id) {
    switch (id) {
        case kRegisterEvents:
            send(QmiMessage(id).add(0x01, kEvents));
            break;
        // The modem refuses every session ("engine locked") until somebody unlocks the receiver.
        // A waiting session is started when it has confirmed that.
        case kSetEngineLock:
            send(QmiMessage(id).add(0x01, kLockNone));
            break;
        case kSetOperationMode:
            send(QmiMessage(id).add(0x01, kModeStandalone));
            break;
        case kSetNmeaTypes:
            send(QmiMessage(id).add(0x01, kNmeaTypes));
            break;
    }
}

void LocService::sendStart() {
    mLastMessage = Clock::now();
    mFinished = false;
    send(QmiMessage(kStart)
                 .add(0x01, kSession)
                 .add(0x10, mSingle ? kSingle : kPeriodic)
                 .add(0x11, kAccuracyHigh)
                 .add(0x12, kIntermediateOff)
                 .add(0x13, mIntervalMs));
}

void LocService::startSession(uint32_t intervalMs, bool single) {
    std::lock_guard lock(mLock);
    if (mActive && mReady) send(QmiMessage(kStop).add(0x01, kSession));  // new settings
    mActive = true;
    mSingle = single;
    mIntervalMs = std::max(intervalMs, 100u);
    mStartAgain.reset();
    mFinished = false;
    mLastMessage = Clock::now();
    if (mReady) sendStart();
    wake();
}

void LocService::stopSession() {
    std::lock_guard lock(mLock);
    if (!mActive) return;
    mActive = false;
    mStartAgain.reset();
    send(QmiMessage(kStop).add(0x01, kSession));
}

void LocService::injectTime(int64_t utcMs, uint32_t uncertaintyMs) {
    std::lock_guard lock(mLock);
    send(QmiMessage(kInjectTime).add(0x01, static_cast<uint64_t>(utcMs)).add(0x02, uncertaintyMs));
}

void LocService::injectPosition(double latitude, double longitude, float accuracyMeters,
                                int64_t utcMs) {
    std::lock_guard lock(mLock);
    QmiMessage message(kInjectPosition);
    message.add(0x10, latitude)
            .add(0x11, longitude)
            .add(0x12, accuracyMeters)
            .add(0x13, static_cast<uint8_t>(68))  // percent, Android's definition of accuracy
            .add(0x14, kReliabilityMedium);
    if (utcMs > 0) message.add(0x1b, static_cast<uint64_t>(utcMs));
    send(message);
}

void LocService::deleteAssistanceData() {
    std::lock_guard lock(mLock);
    send(QmiMessage(kDeleteAssistanceData).add(0x01, static_cast<uint8_t>(1)));
}

void LocService::injectOrbits(std::vector<uint8_t> data) {
    std::lock_guard lock(mLock);
    if (data.empty() || data.size() > 1024 * 1024) return;
    mOrbits = std::move(data);
    mOrbitsSince = android::base::boot_clock::now();
    startUpload();
}

void LocService::startUpload() {
    uint16_t parts = (mOrbits.size() + kOrbitPartSize - 1) / kOrbitPartSize;
    LOG(INFO) << "orbit data: " << mOrbits.size() << " bytes in " << parts << " parts";
    mUpload = Upload{parts, 1};
    sendOrbits();
}

// One part; the next one follows when the modem has confirmed it
void LocService::sendOrbits() {
    size_t offset = (mUpload->next - 1) * kOrbitPartSize;
    uint16_t size = std::min(kOrbitPartSize, mOrbits.size() - offset);
    std::vector<uint8_t> part(sizeof(size) + size);
    memcpy(part.data(), &size, sizeof(size));
    memcpy(part.data() + sizeof(size), mOrbits.data() + offset, size);
    if (!send(QmiMessage(kInjectOrbits)
                      .add(0x01, static_cast<uint32_t>(mOrbits.size()))
                      .add(0x02, mUpload->parts)
                      .add(0x03, mUpload->next)
                      .add(0x04, part.data(), part.size()))) {
        mUpload.reset();
    }
}

bool LocService::send(const QmiMessage& message) {
    if (!mServer) return false;
    if (++mTransaction == 0) ++mTransaction;
    auto data = message.serialize(mTransaction);
    for (int i = 0; i < 20; i++) {
        if (sendto(mSocket, data.data(), data.size(), 0, reinterpret_cast<sockaddr*>(&*mServer),
                   sizeof(*mServer)) >= 0) {
            mPending[mTransaction] = {message.id(), Clock::now()};
            wake();
            return true;
        }
        if (errno != EAGAIN) break;
        usleep(5000);  // the channel to the modem is full for a moment
    }
    PLOG(ERROR) << "message " << std::hex << message.id() << " not sent";
    return false;
}

void LocService::handleResponse(const QmiMessage& message) {
    std::lock_guard lock(mLock);
    auto it = mPending.find(message.transaction());
    if (it == mPending.end()) return;  // the modem answers some requests twice
    mPending.erase(it);

    auto result = message.get<uint16_t>(kResult);
    if (result && *result == 0) return;
    const auto* field = message.field(kResult);
    int error = field ? QmiMessage::at<uint16_t>(*field, 2).value_or(-1) : -1;
    LOG(ERROR) << "message " << std::hex << message.id() << " refused, error " << std::dec << error;
    if (message.id() == kStart && mActive) mStartAgain = Clock::now() + kStartAgain;
    switch (message.id()) {
        case kRegisterEvents:
        case kSetEngineLock:
        case kSetOperationMode:
        case kSetNmeaTypes:
        case kInjectTime:
        case kInjectPosition:
            if (mRepeats >= kRepeats) break;
            mRepeat.insert(message.id());
            if (!mRepeatAt) {
                mRepeats++;
                mRepeatAt = Clock::now() + kRepeatTime;
            }
            break;
    }
    if (message.id() == kInjectOrbits) mUpload.reset();
}

void LocService::handleMessage(const QmiMessage& message) {
    if (message.kind() == QmiMessage::kResponse) {
        handleResponse(message);
        return;
    }
    if (message.kind() != QmiMessage::kIndication) return;

    {
        std::lock_guard lock(mLock);
        mLastMessage = Clock::now();
    }

    // Results of requests have the status first, reports have their own fields
    switch (message.id()) {
        case kPositionReport:
            if (message.get<uint32_t>(0x01) == 0u) {
                std::lock_guard lock(mLock);
                mFinished = mSingle;
            }
            mListener.onPosition(message);
            break;
        case kSatelliteReport:
            mListener.onSatellites(message);
            break;
        case kNmea: {
            const auto* text = message.field(0x10) ?: message.field(0x01);  // long or short form
            if (text) {
                mListener.onNmea(std::string(text->begin(), std::find(text->begin(), text->end(), 0)));
            }
            break;
        }
        case kTimeWanted:
            mListener.onTimeWanted();
            break;
        case kOrbitsWanted:
            mListener.onOrbitsWanted();
            break;
        case kPositionWanted:
            mListener.onPositionWanted();
            break;
        case kEngineState:
            mListener.onEngine(message.get<uint32_t>(0x01).value_or(0) == 1);
            break;
        case kInjectOrbits: {
            std::lock_guard lock(mLock);
            uint32_t status = message.get<uint32_t>(0x01).value_or(~0u);
            if (!mUpload) break;
            if (status != 0) {
                LOG(ERROR) << "orbit data refused at part " << mUpload->next << ", status "
                           << status;
                mUpload.reset();
            } else if (mUpload->next == mUpload->parts) {
                LOG(INFO) << "orbit data taken";
                mUpload.reset();
            } else {
                mUpload->next++;
                sendOrbits();
            }
            break;
        }
        case kSetEngineLock: {
            std::lock_guard lock(mLock);
            uint32_t status = message.get<uint32_t>(0x01).value_or(~0u);
            LOG(INFO) << "receiver unlocked, status " << status;
            mReady = true;
            if (mActive) sendStart();
            // A modem that has just started knows nothing, and it asks for orbit data only after a
            // minute
            if (!mOrbits.empty() &&
                android::base::boot_clock::now() - mOrbitsSince < kOrbitsValid) {
                startUpload();
            }
            mRepeat.insert({kInjectTime, kInjectPosition});
            if (!mRepeatAt) mRepeatAt = Clock::now() + 1s;
            break;
        }
        case kSetOperationMode:
        case kSetNmeaTypes:
        case kInjectTime:
        case kInjectPosition:
        case kDeleteAssistanceData: {
            uint32_t status = message.get<uint32_t>(0x01).value_or(~0u);
            if (status != 0) {
                LOG(WARNING) << "message " << std::hex << message.id() << " failed, status "
                             << std::dec << status;
            }
            break;
        }
        default:
            break;
    }
}

}  // namespace spartan
