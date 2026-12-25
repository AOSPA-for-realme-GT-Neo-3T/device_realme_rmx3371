/*
 * Copyright (C) 2026 bibindasb
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "android.hardware.biometrics.fingerprint-service.spartan"

#include "AncDevice.h"

#include <atomic>
#include <cstring>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>

#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>

#include <android-base/properties.h>
#include <log/log.h>

namespace aidl::android::hardware::biometrics::fingerprint {

namespace {

constexpr char kLibrary[] = "anc.hal.so";
constexpr char kHbm[] = "/sys/kernel/oplus_display/hbm";
const char* const kNetlinkEvent[] = {
        "/sys/devices/platform/fingerprint/netlink_event",
        "/sys/bus/platform/devices/fingerprint/netlink_event",
};

/* What the library is doing, to drop the messages it sends after the end. */
enum Op { OP_NONE, OP_ENROLL, OP_AUTH };

struct Lib {
    int (*InitFingerprintDevice)(void**);
    int (*DeinitFingerprintDevice)(void*);
    void (*SetEnrollCallBackFunction)(void*, void*);
    void (*SetAcquireCallBackFunction)(void*, void*);
    void (*SetAuthenticateCallBackFunction)(void*, void*);
    void (*SetErrorCallBackFunction)(void*, void*);
    void (*SetRemoveCallBackFunction)(void*, void*);
    void (*SetEnumerateCallBackFunction)(void*, void*);
    void (*SetExcuteCommandCallBackFunction)(void*, void*);
    void (*SetExternalWorkerFunction)(void*, void*);
    uint64_t (*AncPreEnroll)(void*);
    int (*AncEnroll)(void*, const uint8_t*, uint32_t, uint32_t);
    int (*AncPostEnroll)(void*);
    uint64_t (*AncGetAuthenticatorId)(void*);
    int (*AncCancel)(void*);
    int (*AncEnumerate)(void*);
    int (*AncRemove)(void*, uint32_t, uint32_t);
    int (*AncSetActiveGroup)(void*, uint32_t, const char*);
    int (*AncAuthenticate)(void*, uint64_t, uint32_t);
};

Lib sLib;
void* sAnc;
fingerprint_device_t sDevice;
fingerprint_notify_t sNotify;
std::atomic<int> sOp{OP_NONE};
std::mutex sPointerLock;
bool sPointerDown;

/*
 * A touch begins when the finger reaches the edge of the sensor, and with the
 * light ready after a few milliseconds the picture is often taken before the
 * finger lies on it. The library takes one picture per touch. So a miss is not
 * reported while the finger stays down: the library gets the touch again and
 * takes another picture, with the light still on. All under sPointerLock.
 */
constexpr int kMaxRetries = 2;
constexpr auto kRetryDelay = std::chrono::milliseconds(10);
struct {
    unsigned int id;    /* counts touches */
    int x, y;
    int retries;
    bool goodPicture;   /* held back: SystemUI turns the light off with it */
    bool missed;        /* held back: "not recognised" */
} sTouch;

/*
 * SystemUI shows the light and a dim layer in one frame, and the kernel turns HBM on and off with
 * that frame. Without it (LineageOS) HBM is switched here.
 */
bool hbmFollowsFrame() {
    static const bool follows =
            ::android::base::GetBoolProperty("ro.vendor.spartan.frame_light", false);
    return follows;
}

void writeFile(const char* path, const std::string& value) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        ALOGE("open %s: %s", path, strerror(errno));
        return;
    }
    if (write(fd, value.c_str(), value.size()) < 0)
        ALOGE("write '%s' to %s: %s", value.c_str(), path, strerror(errno));
    close(fd);
}

void netlinkEvent(const std::string& event) {
    for (const char* path : kNetlinkEvent) {
        if (!access(path, W_OK)) {
            writeFile(path, event);
            return;
        }
    }
    ALOGE("no netlink_event node for '%s'", event.c_str());
}

void notify(const fingerprint_msg_t& msg) {
    if (sNotify) sNotify(&msg);
}

void notifyGoodPicture() {
    fingerprint_msg_t msg = {};
    msg.type = FINGERPRINT_ACQUIRED;
    msg.data.acquired.acquired_info = FINGERPRINT_ACQUIRED_GOOD;
    notify(msg);
}

void notifyMiss() {
    fingerprint_msg_t msg = {};
    msg.type = FINGERPRINT_AUTHENTICATED;
    notify(msg);
}

/* The library is still busy with the last picture while it reports the result. */
void retryLater(unsigned int id) {
    std::thread([id] {
        std::this_thread::sleep_for(kRetryDelay);
        std::lock_guard<std::mutex> lock(sPointerLock);
        if (!sPointerDown || sTouch.id != id || sOp != OP_AUTH) return;
        ALOGI("picture %d of this touch", sTouch.retries + 1);
        netlinkEvent("touch_up 540 2192");
        netlinkEvent("touch_down " + std::to_string(sTouch.x) + " " + std::to_string(sTouch.y));
        netlinkEvent("ui_ready");
    }).detach();
}

/*
 * A finger on the sensor area wakes the screen while it is off (touch driver
 * gesture mode), once there is a fingerprint to unlock with.
 */
constexpr char kFodWake[] = "/sys/bus/i2c/devices/13-0038/fod_wake_enable";
int sEnumerated;

void setFodWake(bool enable) {
    writeFile(kFodWake, enable ? "1" : "0");
}

/*
 * The operation is over: Android finishes the client on this result, so the
 * lift that follows reaches no client and never comes down to the HAL. End
 * the touch here instead (HBM off, touch_up), or HBM stays on.
 */
void endOperation() {
    sOp = OP_NONE;
    AncDevicePointerUp();
}

/* ---- callbacks from the library, argument order as the stock service ---- */

void onEnroll(void*, uint32_t fid, uint32_t gid, uint32_t remaining) {
    fingerprint_msg_t msg = {};
    msg.type = FINGERPRINT_TEMPLATE_ENROLLING;
    msg.data.enroll.finger.fid = fid;
    msg.data.enroll.finger.gid = gid;
    msg.data.enroll.samples_remaining = remaining;
    if (!remaining) {
        endOperation();
        setFodWake(true);
    }
    notify(msg);
}

void onAcquired(void*, int info, int vendor) {
    /*
     * 6 (FINGERPRINT_ACQUIRED_DETECTED) comes when the library is ready for
     * a finger, not when one lands, and 1000+ codes have no strings here.
     */
    if (info < FINGERPRINT_ACQUIRED_GOOD || info > FINGERPRINT_ACQUIRED_TOO_FAST) {
        ALOGD("acquired %d (vendor %d) not forwarded", info, vendor);
        return;
    }
    if (info == FINGERPRINT_ACQUIRED_GOOD && sOp == OP_AUTH) {
        std::lock_guard<std::mutex> lock(sPointerLock);
        if (sPointerDown) {
            sTouch.goodPicture = true;
            return;
        }
    }
    fingerprint_msg_t msg = {};
    msg.type = FINGERPRINT_ACQUIRED;
    msg.data.acquired.acquired_info = static_cast<fingerprint_acquired_info_t>(info);
    notify(msg);
}

void onAuthenticated(void*, uint32_t fid, uint32_t gid, const uint8_t* hat, uint32_t len) {
    fingerprint_msg_t msg = {};
    msg.type = FINGERPRINT_AUTHENTICATED;
    msg.data.authenticated.finger.fid = fid;
    msg.data.authenticated.finger.gid = gid;

    bool goodPicture;
    {
        std::lock_guard<std::mutex> lock(sPointerLock);
        if (!fid && sPointerDown && sOp == OP_AUTH && sTouch.retries < kMaxRetries) {
            sTouch.retries++;
            sTouch.missed = true;
            retryLater(sTouch.id);
            return;
        }
        goodPicture = sTouch.goodPicture;
        sTouch.goodPicture = sTouch.missed = false;
    }
    if (goodPicture) notifyGoodPicture();

    if (fid) {
        if (hat && len == sizeof(hw_auth_token_t))
            memcpy(&msg.data.authenticated.hat, hat, sizeof(hw_auth_token_t));
        else
            ALOGE("auth token of %u bytes, expected %zu", len, sizeof(hw_auth_token_t));
        endOperation();
    }
    notify(msg);
}

void onError(void*, int error, int vendor) {
    /*
     * The library reports CANCELED for our own cancel (the session reports
     * that itself), and an UNABLE_TO_PROCESS after a completed enrollment.
     */
    int op = sOp.exchange(OP_NONE);
    if (error == FINGERPRINT_ERROR_CANCELED || op == OP_NONE || error == 0) {
        ALOGD("error %d (vendor %d) not forwarded, op %d", error, vendor, op);
        return;
    }
    AncDevicePointerUp();
    fingerprint_msg_t msg = {};
    msg.type = FINGERPRINT_ERROR;
    msg.data.error = static_cast<fingerprint_error_t>(error);
    notify(msg);
}

void onRemoved(void*, uint32_t fid, uint32_t gid, uint32_t remaining) {
    fingerprint_msg_t msg = {};
    msg.type = FINGERPRINT_TEMPLATE_REMOVED;
    msg.data.removed.finger.fid = fid;
    msg.data.removed.finger.gid = gid;
    msg.data.removed.remaining_templates = remaining;
    notify(msg);
}

void onEnumerate(void*, uint32_t fid, uint32_t gid, uint32_t remaining) {
    fingerprint_msg_t msg = {};
    msg.type = FINGERPRINT_TEMPLATE_ENUMERATING;
    msg.data.enumerated.finger.fid = fid;
    msg.data.enumerated.finger.gid = gid;
    msg.data.enumerated.remaining_templates = remaining;
    if (fid) sEnumerated++;
    if (!remaining) {
        setFodWake(sEnumerated > 0);
        sEnumerated = 0;
    }
    notify(msg);
}

void onExecuteCommand(void*, int cmd, int, const uint8_t*, uint32_t len) {
    ALOGD("execute command %d, %u bytes", cmd, len);
}

int onExternalWork(void*, int type, void*, uint32_t len) {
    ALOGD("external work %d, %u bytes", type, len);
    return 0;
}

/* ---- fingerprint_device_t ---------------------------------------------- */

int setNotify(fingerprint_device_t*, fingerprint_notify_t notify) {
    sNotify = notify;
    return 0;
}

uint64_t preEnroll(fingerprint_device_t*) {
    return sLib.AncPreEnroll(sAnc);
}

int enroll(fingerprint_device_t*, const hw_auth_token_t* hat, uint32_t gid, uint32_t timeout) {
    sOp = OP_ENROLL;
    int ret = sLib.AncEnroll(sAnc, reinterpret_cast<const uint8_t*>(hat), gid, timeout);
    if (ret) sOp = OP_NONE;
    return ret;
}

int postEnroll(fingerprint_device_t*) {
    return sLib.AncPostEnroll(sAnc);
}

uint64_t getAuthenticatorId(fingerprint_device_t*) {
    return sLib.AncGetAuthenticatorId(sAnc);
}

int cancel(fingerprint_device_t*) {
    sOp = OP_NONE;
    AncDevicePointerUp();
    return sLib.AncCancel(sAnc);
}

int enumerate(fingerprint_device_t*) {
    return sLib.AncEnumerate(sAnc);
}

int remove(fingerprint_device_t*, uint32_t gid, uint32_t fid) {
    return sLib.AncRemove(sAnc, gid, fid);
}

int setActiveGroup(fingerprint_device_t*, uint32_t gid, const char* path) {
    return sLib.AncSetActiveGroup(sAnc, gid, path);
}

int authenticate(fingerprint_device_t*, uint64_t operationId, uint32_t gid) {
    sOp = OP_AUTH;
    int ret = sLib.AncAuthenticate(sAnc, operationId, gid);
    if (ret) sOp = OP_NONE;
    return ret;
}

int closeDevice(hw_device_t*) {
    AncDevicePointerUp();
    int ret = sLib.DeinitFingerprintDevice(sAnc);
    sAnc = nullptr;
    return ret;
}

bool loadLibrary() {
    void* h = dlopen(kLibrary, RTLD_NOW);
    if (!h) {
        ALOGE("dlopen %s: %s", kLibrary, dlerror());
        return false;
    }
#define SYM(n)                                             \
    do {                                                   \
        *reinterpret_cast<void**>(&sLib.n) = dlsym(h, #n); \
        if (!sLib.n) {                                     \
            ALOGE("%s: missing %s", kLibrary, #n);         \
            return false;                                  \
        }                                                  \
    } while (0)
    SYM(InitFingerprintDevice);
    SYM(DeinitFingerprintDevice);
    SYM(SetEnrollCallBackFunction);
    SYM(SetAcquireCallBackFunction);
    SYM(SetAuthenticateCallBackFunction);
    SYM(SetErrorCallBackFunction);
    SYM(SetRemoveCallBackFunction);
    SYM(SetEnumerateCallBackFunction);
    SYM(SetExcuteCommandCallBackFunction);
    SYM(SetExternalWorkerFunction);
    SYM(AncPreEnroll);
    SYM(AncEnroll);
    SYM(AncPostEnroll);
    SYM(AncGetAuthenticatorId);
    SYM(AncCancel);
    SYM(AncEnumerate);
    SYM(AncRemove);
    SYM(AncSetActiveGroup);
    SYM(AncAuthenticate);
#undef SYM
    return true;
}

}  // namespace

fingerprint_device_t* AncDeviceOpen(fingerprint_notify_t notify) {
    if (!loadLibrary()) return nullptr;

    int ret = sLib.InitFingerprintDevice(&sAnc);
    if (ret || !sAnc) {
        ALOGE("InitFingerprintDevice: %d", ret);
        return nullptr;
    }
    sLib.SetEnrollCallBackFunction(sAnc, reinterpret_cast<void*>(onEnroll));
    sLib.SetAcquireCallBackFunction(sAnc, reinterpret_cast<void*>(onAcquired));
    sLib.SetAuthenticateCallBackFunction(sAnc, reinterpret_cast<void*>(onAuthenticated));
    sLib.SetErrorCallBackFunction(sAnc, reinterpret_cast<void*>(onError));
    sLib.SetRemoveCallBackFunction(sAnc, reinterpret_cast<void*>(onRemoved));
    sLib.SetEnumerateCallBackFunction(sAnc, reinterpret_cast<void*>(onEnumerate));
    sLib.SetExcuteCommandCallBackFunction(sAnc, reinterpret_cast<void*>(onExecuteCommand));
    sLib.SetExternalWorkerFunction(sAnc, reinterpret_cast<void*>(onExternalWork));

    sDevice.common.tag = HARDWARE_DEVICE_TAG;
    sDevice.common.version = FINGERPRINT_MODULE_API_VERSION_2_1;
    sDevice.common.close = closeDevice;
    sDevice.set_notify = setNotify;
    sDevice.pre_enroll = preEnroll;
    sDevice.enroll = enroll;
    sDevice.post_enroll = postEnroll;
    sDevice.get_authenticator_id = getAuthenticatorId;
    sDevice.cancel = cancel;
    sDevice.enumerate = enumerate;
    sDevice.remove = remove;
    sDevice.set_active_group = setActiveGroup;
    sDevice.authenticate = authenticate;
    setNotify(&sDevice, notify);

    ALOGI("%s initialised", kLibrary);
    return &sDevice;
}

/*
 * The order and the touch_up coordinates follow what the stock service sends
 * (checked with a test harness on this sensor): touch_down, HBM on, then
 * ui_ready once the lit area is on screen; touch_up and HBM off on lift.
 * HBM takes effect with the next frame on this command-mode panel, which
 * SystemUI's illumination drawing provides.
 */
void AncDevicePointerDown(int x, int y) {
    std::lock_guard<std::mutex> lock(sPointerLock);
    sTouch = {.id = sTouch.id + 1, .x = x, .y = y};
    netlinkEvent("touch_down " + std::to_string(x) + " " + std::to_string(y));
    if (!hbmFollowsFrame()) writeFile(kHbm, "1");
    sPointerDown = true;
}

void AncDevicePointerUp() {
    std::unique_lock<std::mutex> lock(sPointerLock);
    if (!sPointerDown) return;
    netlinkEvent("touch_up 540 2192");
    if (!hbmFollowsFrame()) writeFile(kHbm, "0");
    sPointerDown = false;

    /* Lifted before the next picture: report the miss now, if anybody still waits for it */
    const bool goodPicture = sTouch.goodPicture, missed = sTouch.missed;
    sTouch.goodPicture = sTouch.missed = false;
    lock.unlock();
    if (sOp != OP_AUTH) return;
    if (goodPicture) notifyGoodPicture();
    if (missed) notifyMiss();
}

void AncDeviceUiReady() {
    netlinkEvent("ui_ready");
}

}  // namespace aidl::android::hardware::biometrics::fingerprint
