/*
 * Copyright (C) 2026 bibindasb
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <hardware/fingerprint.h>

namespace aidl::android::hardware::biometrics::fingerprint {

/*
 * The JIIOV fingerprint library (anc.hal.so, from the stock vendor image)
 * has its own entry points (InitFingerprintDevice, AncEnroll, ...) instead of
 * a fingerprint HAL module. AncDeviceOpen() loads it and returns it dressed as
 * a legacy fingerprint_device_t, so the session code can stay as in Lineage's
 * AIDL wrapper. Messages from the library reach the notify callback in the
 * legacy fingerprint_msg_t form.
 *
 * The library learns about the finger and the lit sensor area through
 * netlink events that the kernel driver relays from
 * /sys/devices/platform/fingerprint/netlink_event; the AncDevicePointer*()
 * and AncDeviceUiReady() calls send them, and switch the panel's HBM.
 */
fingerprint_device_t* AncDeviceOpen(fingerprint_notify_t notify);
void AncDevicePointerDown(int x, int y);
void AncDevicePointerUp();
void AncDeviceUiReady();

}  // namespace aidl::android::hardware::biometrics::fingerprint
