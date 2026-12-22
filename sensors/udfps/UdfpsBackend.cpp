/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Doze UDFPS sensor for the mainline Sensors HAL.
 *
 * While the panel is off, the touchscreen (edt-ft5x06, FT3658U gesture mode)
 * reports a finger on the fingerprint area through
 * /sys/bus/i2c/devices/13-0038/fod_state ("x,y,pressed", sysfs_notify on
 * change). This one-shot wake-up sensor turns that into an
 * org.lineageos.sensor.udfps event: SystemUI's doze service then shows the
 * fingerprint icon and starts authentication without waking the screen.
 * Same sensor contract as LineageOS hardware/oplus sensors/udfps.
 */

#define LOG_TAG "sensors-udfps"

#include <libsensors_mainline/SensorBackend.h>

#include <android-base/logging.h>
#include <android-base/unique_fd.h>

#include <fcntl.h>
#include <poll.h>
#include <time.h>
#include <unistd.h>

#include <cstdio>
#include <mutex>
#include <thread>

namespace aidl::android::hardware::sensors::mainline {
namespace {

constexpr char kFodState[] = "/sys/bus/i2c/devices/13-0038/fod_state";
constexpr int32_t kHandle = 1;

int64_t BootTimeNs() {
    struct timespec ts;
    clock_gettime(CLOCK_BOOTTIME, &ts);
    return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

class UdfpsBackend : public ISensorBackend {
  public:
    ~UdfpsBackend() override { Deinitialize(); }

    std::string GetName() const override { return "udfps"; }

    int32_t Initialize(const PostEventsCallback& callback) override {
        post_events_ = callback;
        fd_.reset(open(kFodState, O_RDONLY | O_CLOEXEC));
        if (fd_ < 0) {
            PLOG(WARNING) << "open " << kFodState << ", no UDFPS sensor";
            return 0;
        }
        int pipe_fds[2];
        if (pipe2(pipe_fds, O_CLOEXEC) < 0) {
            PLOG(ERROR) << "pipe2";
            fd_.reset();
            return 0;
        }
        wake_read_.reset(pipe_fds[0]);
        wake_write_.reset(pipe_fds[1]);
        thread_ = std::thread([this] { Run(); });
        LOG(INFO) << "UDFPS sensor on " << kFodState;
        return 0;
    }

    void Deinitialize() override {
        if (thread_.joinable()) {
            stop_ = true;
            char c = 0;
            (void)!write(wake_write_.get(), &c, 1);
            thread_.join();
        }
    }

    std::vector<SensorInfo> GetSensorsList() override {
        if (fd_ < 0) return {};
        SensorInfo info;
        info.sensorHandle = kHandle;
        info.name = "UDFPS Sensor";
        info.vendor = "RMX3371";
        info.version = 1;
        info.type = static_cast<SensorType>(static_cast<int32_t>(SensorType::DEVICE_PRIVATE_BASE) + 1);
        info.typeAsString = "org.lineageos.sensor.udfps";
        info.maxRange = 2400.0f;
        info.resolution = 1.0f;
        info.power = 0.0f;
        info.minDelayUs = -1;
        info.maxDelayUs = 0;
        info.fifoReservedEventCount = 0;
        info.fifoMaxEventCount = 0;
        info.requiredPermission = "";
        info.flags = SensorInfo::SENSOR_FLAG_BITS_ONE_SHOT_MODE |
                     SensorInfo::SENSOR_FLAG_BITS_WAKE_UP;
        return {info};
    }

    int32_t Activate(int32_t sensor_handle, bool enabled) override {
        if (sensor_handle != kHandle) return -EINVAL;
        std::lock_guard<std::mutex> lock(mutex_);
        armed_ = enabled;
        return 0;
    }

    int32_t Batch(int32_t, int64_t, int64_t) override { return 0; }
    int32_t Flush(int32_t) override { return kFlushHandledByFrontend; }
    int32_t SetOperationMode(OperationMode) override { return 0; }

  private:
    // Reads fod_state; true if the finger is down. Also re-arms sysfs poll.
    bool ReadState(int* x, int* y) {
        char buf[64] = {};
        if (lseek(fd_.get(), 0, SEEK_SET) < 0) return false;
        ssize_t n = read(fd_.get(), buf, sizeof(buf) - 1);
        if (n <= 0) return false;
        int pressed = 0;
        if (sscanf(buf, "%d,%d,%d", x, y, &pressed) != 3) return false;
        return pressed > 0;
    }

    void Run() {
        int x, y;
        ReadState(&x, &y);  // sysfs poll needs a read before the first wait
        while (!stop_) {
            struct pollfd fds[2] = {
                    {.fd = wake_read_.get(), .events = POLLIN},
                    {.fd = fd_.get(), .events = POLLPRI | POLLERR},
            };
            if (poll(fds, 2, -1) < 0) {
                if (errno == EINTR) continue;
                PLOG(ERROR) << "poll";
                return;
            }
            if (stop_) return;
            if (!(fds[1].revents & (POLLPRI | POLLERR))) continue;
            if (!ReadState(&x, &y)) continue;

            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!armed_) continue;
                armed_ = false;  // one-shot: the framework arms it again
            }
            Event event;
            event.sensorHandle = kHandle;
            event.sensorType = static_cast<SensorType>(
                    static_cast<int32_t>(SensorType::DEVICE_PRIVATE_BASE) + 1);
            event.timestamp = BootTimeNs();
            Event::EventPayload::Data data;
            data.values.fill(0.0f);
            data.values[0] = x;  // screen x
            data.values[1] = y;  // screen y
            event.payload.set<Event::EventPayload::Tag::data>(data);
            LOG(INFO) << "finger on the sensor at " << x << "," << y;
            post_events_({event}, true);
        }
    }

    PostEventsCallback post_events_;
    ::android::base::unique_fd fd_, wake_read_, wake_write_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::mutex mutex_;
    bool armed_ = false;
};

}  // namespace
}  // namespace aidl::android::hardware::sensors::mainline

DEFINE_SENSOR_BACKEND(::aidl::android::hardware::sensors::mainline::UdfpsBackend, 0)
