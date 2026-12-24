/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "gnss-service"

#include <string>

#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include "Gnss.h"

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(1);
    ABinderProcess_startThreadPool();

    auto gnss = ndk::SharedRefBase::make<rmx3371::Gnss>();
    const std::string name = std::string(rmx3371::Gnss::descriptor) + "/default";
    CHECK_EQ(AServiceManager_addService(gnss->asBinder().get(), name.c_str()), STATUS_OK)
            << "cannot register " << name;

    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;  // not reached
}
