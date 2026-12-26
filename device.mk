#
# SPDX-FileCopyrightText: The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#

DEVICE_PATH := device/realme/spartan

# A/B: set here (product stage) as well, so the mainline option files pick the boot HAL
# (TARGET_BOOT_HAL) and update_verifier: the realme ABL switches slots when a slot is never
# marked successful.
AB_OTA_UPDATER := true
TARGET_BOOT_HAL := qcom-caf-aidl

# Slot switching on UFS goes through the upstream ufs-bsg interface. AOSPA's boot control
# HAL has to be told so; the LineageOS one uses it by default.
$(call soong_config_set,ufsbsg,ufsframework,bsg)

# Kernel: set here (product stage) as well as in BoardConfig.mk, so that
# optional/prebuilt_kernel copies it on ROMs that do not install TARGET_PREBUILT_KERNEL
# themselves (LineageOS does)
TARGET_PREBUILT_KERNEL := $(DEVICE_PATH)/prebuilt/Image
TARGET_KERNEL_MIXED_MODE := false

# Platform patches (patches/), which a repo sync drops. Stop here rather than build a ROM
# that crash-loops (ClatCoordinator, every ROM), has no recovery (minui, AOSPA), whose video
# decoders fail (v4l2_codec2, every ROM) or that needs the GPU for SD video (drm_hwcomposer).
SPARTAN_UNPATCHED := $(shell grep -l -e 'ALOGF..context of' -e primary_smart_plane_id \
    packages/modules/Connectivity/service/jni/com_android_server_connectivity_ClatCoordinator.cpp \
    bootable/recovery/minui/graphics_drm.cpp) \
    $(shell grep -L -e AidlBufferPoolData -e reuseVideoFrame -e dropReference -e no_buffers -e 'BT[.]601' -e 'Layers without a buffer' \
    external/v4l2_codec2/components/VideoFramePool.cpp external/v4l2_codec2/v4l2/V4L2Decoder.cpp \
    external/v4l2_codec2/components/DecodeComponent.cpp \
    external/v4l2_codec2/v4l2/V4L2DevicePoller.cpp \
    external/drm_hwcomposer-upstream/hwc3/ComposerClientUtils.cpp \
    external/drm_hwcomposer-upstream/compositor/CompositionPlanner.h)
ifneq ($(strip $(SPARTAN_UNPATCHED)),)
$(error Not patched: $(SPARTAN_UNPATCHED). Run $(DEVICE_PATH)/tools/apply-patches.sh)
endif

# SoC (must be set before mainline/qcom-common is inherited)
TARGET_QCOM_SOC_FAMILY := sm8250

# Vibrator: AW8697 LRA (kernel aw8695-haptics, an input force-feedback device) through the
# mainline vibrator HAL (hardware/mainline/common/interfaces/vibrator/mainline, an APEX)
TARGET_VIBRATOR_HAL := mainline
# Sensors: mainline sensors HAL, libssc backend (sensors on the SLPI, reached over QMI/QRTR)
TARGET_SENSORS_HAL := mainline
# Verified 181/192 s2idle suspends with 0 resume failures; removes suspend_blocker.
TARGET_SUPPORTS_SUSPEND := true

# Light and USB HALs: LineageOS's, carried in light/ and usb/ so that the device
# also builds on ROMs without hardware/lineage/interfaces
TARGET_LIGHT_HAL := spartan
TARGET_USB_HAL := spartan
PRODUCT_PACKAGES += \
    android.hardware.light-service.spartan \
    android.hardware.usb-service.spartan

# Thermal HAL (linaro libpm, reads the kernel thermal zones over thermal netlink). The kernel does
# the throttling (DT thermal zones); the HAL reports temperatures / thermal status to Android.
TARGET_THERMAL_HAL := linaro-libpm

# Power HAL: AOSP's example plus double tap to wake (power/)
TARGET_POWER_HAL := spartan

# Video decoding on the SoC's video block with LineageOS's V4L2 Codec2 service. The kernel must
# use the iris driver: with venus this service can't start any decoder. Decoders only; recording
# stays in software until the encoder has been tested.
# manifest/aospa replaces AOSPA's external/v4l2_codec2, a CAF copy without the AIDL service.
# Pool mask: LineageOS's value for the AIDL service (0x1f50000) and GRALLOC (bit 17), which apps
# need that read the pictures instead of showing them.
TARGET_MEDIA_C2_HAL := v4l2_codec2
TARGET_V4L2_CODEC2_USE_EXAMPLE_CONFIGURATION := false
PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/media/media_codecs_c2.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs_c2.xml
PRODUCT_VENDOR_PROPERTIES += \
    ro.vendor.v4l2_codec2.decoder.supported.h264=true \
    ro.vendor.v4l2_codec2.decoder.supported.hevc=true \
    ro.vendor.v4l2_codec2.decoder.supported.vp9=true \
    ro.vendor.v4l2_codec2.decode_concurrent_instances=8 \
    debug.stagefright.c2-poolmask=0x1f70000

# Inherit from mainline/qcom-common
$(call inherit-product, device/mainline/qcom-common/mainline_qcom-common.mk)

# A/B (Virtual A/B, as the stock spartan build)
$(call inherit-product, $(SRC_TARGET_DIR)/product/virtual_ab_ota.mk)

# Audio: mainline AIDL audio HAL with ALSA UCM; base UCM files + the spartan card profile
TARGET_AUDIO_MAINLINE_UCM_PROFILES := base
PRODUCT_COPY_FILES += \
    $(call find-copy-subdir-files,*,$(DEVICE_PATH)/audio/ucm2/,$(TARGET_COPY_OUT_VENDOR)/etc/alsa/ucm2/)

# Bluetooth: no aptX Adaptive (see the overlay)
PRODUCT_PACKAGES += \
    SpartanBluetoothOverlay

# Dolby Atmos
$(call inherit-product, $(DEVICE_PATH)/dolby/dolby.mk)

# Bootanimation
TARGET_SCREEN_WIDTH := 1080
TARGET_SCREEN_HEIGHT := 2400

# Dalvik heap
$(call inherit-product, frameworks/native/build/phone-xhdpi-6144-dalvik-heap.mk)

# Dynamic partitions
PRODUCT_USE_DYNAMIC_PARTITIONS := true

# Input: InputReader stays off the haptics force-feedback device (see the file)
PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/input/excluded-input-devices.xml:$(TARGET_COPY_OUT_VENDOR)/etc/excluded-input-devices.xml

# Firmware (from the phone: modem/bluetooth partitions and /vendor/firmware; GPU microcode and
# ath11k amss/m3 from linux-firmware). Paths match the firmware-name properties in the DTS.
SPARTAN_FW := vendor/realme/spartan/firmware
PRODUCT_COPY_FILES += \
    $(call find-copy-subdir-files,*,$(SPARTAN_FW)/,$(TARGET_COPY_OUT_VENDOR)/firmware/)

# Built-in drivers that load firmware at probe (before init starts, ~4-7 s) and never retry:
# ath11k (WiFi), hci_qca (BT), venus, cfg80211 regdb, adreno microcode. The kernel looks in
# /lib/firmware of the boot ramdisk as a fallback to firmware_class.path, so ship them there too.
# (The DSPs are started later by start_all_remoteproc from /vendor/firmware.)
SPARTAN_EARLY_FW := \
    qcom/a650_sqe.fw qcom/a650_gmu.bin qcom/sm8250/realme/spartan/a650_zap.mbn \
    qcom/sm8250/realme/spartan/venus.mbn \
    qca/htbtfw20.tlv qca/htnv20.bin \
    ath11k/QCA6390/hw2.0/amss.bin ath11k/QCA6390/hw2.0/m3.bin \
    ath11k/QCA6390/hw2.0/board-2.bin ath11k/QCA6390/hw2.0/board.bin
PRODUCT_COPY_FILES += \
    $(foreach f,$(SPARTAN_EARLY_FW),$(SPARTAN_FW)/$(f):$(TARGET_COPY_OUT_RAMDISK)/lib/firmware/$(f)) \
    external/linux-firmware-mainline/wireless-regdb/regulatory.db:$(TARGET_COPY_OUT_RAMDISK)/lib/firmware/regulatory.db \
    external/linux-firmware-mainline/wireless-regdb/regulatory.db.p7s:$(TARGET_COPY_OUT_RAMDISK)/lib/firmware/regulatory.db.p7s

# fstab (vendor + first-stage ramdisk copy)
PRODUCT_PACKAGES += \
    fstab.spartan \
    fstab.spartan.ramdisk

# HIDL
PRODUCT_PACKAGES += \
    vndservicemanager

# Images
PRODUCT_BUILD_BOOT_IMAGE := true
PRODUCT_BUILD_RAMDISK_IMAGE := true
PRODUCT_BUILD_RECOVERY_IMAGE := true
PRODUCT_BUILD_SUPER_PARTITION := true

# Init
PRODUCT_PACKAGES += \
    init.spartan.rc \
    init.recovery.spartan.rc \
    ueventd.spartan.rc

# Kernel (prebuilt, see BoardConfig.mk)
PRODUCT_OTA_ENFORCE_VINTF_KERNEL_REQUIREMENTS := false

# memfd instead of ashmem (kernel has the memfd ashmem shim)
PRODUCT_PACKAGES += \
    use_memfd.rc

# Permissions
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.bluetooth.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.bluetooth.xml \
    frameworks/native/data/etc/android.hardware.bluetooth_le.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.bluetooth_le.xml \
    frameworks/native/data/etc/android.hardware.touchscreen.multitouch.jazzhand.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.touchscreen.multitouch.jazzhand.xml \
    frameworks/native/data/etc/android.hardware.usb.accessory.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.usb.accessory.xml

# Scoped storage
$(call inherit-product, $(SRC_TARGET_DIR)/product/emulated_storage.mk)

# Shipping API level
TARGET_FOLLOWS_LATEST_SHIPPING_API_LEVEL := true

# Thermal HAL configuration (thermal/thermal-spartan.json)
PRODUCT_PACKAGES += \
    thermal-spartan.json

PRODUCT_VENDOR_PROPERTIES += \
    vendor.thermal.config=thermal-spartan.json

# Brightness and refresh rate of a hot phone
PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/displayconfig/display_port_0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/displayconfig/display_port_0.xml

# Modem (external SDX55M on PCIe, flashless): MHI modules + boot script (modem/)
PRODUCT_PACKAGES += \
    init.spartan.sdx55.sh \
    spartan_vendor_firmware_qcom_sdx55m_symlink \
    qrtr-lookup

PRODUCT_COPY_FILES += \
    $(call find-copy-subdir-files,*.ko,$(DEVICE_PATH)/prebuilt/modules/,$(TARGET_COPY_OUT_VENDOR)/lib/modules/)

# Sensors (SLPI): hexagonrpcd for the sensors DSP, with the stock sensor configs in the stock layout
# (the registry parser walks /vendor/etc/sensors/config, 84 files, then /odm/etc/sensor/config, 13
# files, and keeps each config's mtime keyed by its full path), the stock sns_reg_config, and the
# downstream socinfo values the configs select on (MTP, soc_id 356). The stock registry in persist (and its
# sns_reg_version) is the read-only lower layer; when the SLPI rewrites registry groups, the writes
# go to /data/vendor/hexagonrpcd/sdsp (-O).
PRODUCT_PACKAGES += \
    hexagonrpcd_sdsp_phony \
    spartan_vendor_etc_hexagonrpcd-root_sensors_sns_reg_version_symlink

PRODUCT_COPY_FILES += \
    $(call find-copy-subdir-files,*.json,vendor/realme/spartan/sensors/vendor-config/,$(TARGET_COPY_OUT_VENDOR)/etc/hexagonrpcd-root/sensors/config/) \
    $(call find-copy-subdir-files,*.json,vendor/realme/spartan/sensors/config/,$(TARGET_COPY_OUT_VENDOR)/etc/hexagonrpcd-root/sensors/odm-config/) \
    $(call find-copy-subdir-files,*,$(DEVICE_PATH)/sensors/socinfo/,$(TARGET_COPY_OUT_VENDOR)/etc/hexagonrpcd-root/socinfo/) \
    $(DEVICE_PATH)/sensors/sns_reg.conf:$(TARGET_COPY_OUT_VENDOR)/etc/hexagonrpcd-root/sensors/sns_reg.conf

# The SLPI needs a few seconds after boot: let the libssc backend retry discovery. Worst case is
# this + 5 s retry pass + ~21 s libssc teardown (two 10 s QMI timeouts, 1 s qrtr) = ~56 s; the HAL
# starts ~15 s before system_server's sensor wait, whose watchdog fires after 60 s blocked.
PRODUCT_VENDOR_PROPERTIES += \
    vendor.sensors.ssc.discovery_wait_ms=30000

# Single-slot AIDL radio over ModemManager's built-in QRTR watcher.
# UiccController needs a service capability to count slot 0. The data XML
# includes subscription and radio access. The userdebug build exercises IRadioVoice. MmTel is still absent.
PRODUCT_PACKAGES += \
    android.hardware.mm-radio-service \
    ModemManager \
    dbus-daemon \
    spartan-dbus.conf \
    spartan-modem-manager.rc \
    mm_udev_rules_candidate \
    mm_udev_rules_qcom_soc \
    mmcli

PRODUCT_PACKAGES_DEBUG += \
    spartan-imsdcm \
    ssccli \
    media-ctl \
    v4l2-ctl

PRODUCT_COPY_FILES += \
    $(foreach f,location.gps telephony.data telephony.messaging sensor.light sensor.proximity,frameworks/native/data/etc/android.hardware.$(f).xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.$(f).xml)

# Engineering only. Allow Android to reach IRadioVoice over ModemManager.
# android.hardware.telephony.ims comes with generic-ims, below.
ifneq (,$(filter eng userdebug,$(TARGET_BUILD_VARIANT)))
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.telephony.calling.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.telephony.calling.xml
endif

# Soong namespaces
PRODUCT_SOONG_NAMESPACES += \
    $(DEVICE_PATH) \
    kernel/mainline/configs

# Brings mobile service back when ModemManager has lost the running modem
PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/netwatch/init.spartan.netwatch.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/init.spartan.netwatch.rc \
    $(DEVICE_PATH)/netwatch/init.spartan.netwatch.sh:$(TARGET_COPY_OUT_VENDOR)/bin/init.spartan.netwatch.sh

# GPS: the location service of the modem over QRTR (gnss/)
PRODUCT_PACKAGES += \
    android.hardware.gnss-service.spartan
PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/gnss/gps_debug.conf:$(TARGET_COPY_OUT_VENDOR)/etc/gps_debug.conf

# Compressed memory: half of the RAM. Android's mmd sets it up, but only if it is told to.
PRODUCT_PRODUCT_PROPERTIES += \
    mmd.zram.enabled=true \
    mmd.zram.size=50% \
    mmd.zram.comp_algorithm=lz4

# VINTF
TARGET_FOLLOWS_LATEST_VINTF_TARGET_LEVEL := true
ifneq ($(wildcard vendor/aospa/target/config),)
DEVICE_FRAMEWORK_COMPATIBILITY_MATRIX_FILE += $(DEVICE_PATH)/vintf/aospa_framework_matrix.xml
endif

# Internal CAMSS provider and external SDX55 configuration service.
PRODUCT_PACKAGES += \
    SpartanApertureOverlay \
    android.hardware.camera.provider-service.spartan \
    spartan-mcfg-reader

PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.camera.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.xml \
    frameworks/native/data/etc/android.hardware.camera.flash-autofocus.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.flash-autofocus.xml \
    frameworks/native/data/etc/android.hardware.camera.front.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.front.xml

# Generic IMS / VoWiFi stack (CarrierSettings, ImsStack, Iwlan, QNS)
$(call inherit-product, hardware/lineage/generic-ims/ims.mk)

# Fingerprint: JIIOV 0301 under-display optical sensor. AIDL HAL on the stock
# library (anc.hal.so) through the upstream QSEECOM TEE driver; the TA
# (ancap64) is in /vendor/firmware, its listeners are qsee-supplicant.
PRODUCT_PACKAGES += \
    android.hardware.biometrics.fingerprint-service.spartan \
    anc.hal \
    libQSEEComAPI \
    libion.spartan \
    qsee-supplicant \
    SpartanSystemUIOverlay

PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.fingerprint.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.fingerprint.xml

PRODUCT_VENDOR_PROPERTIES += \
    persist.vendor.fingerprint.type=udfps_optical \
    persist.vendor.fingerprint.sensor_location=540|2192|94

# Touchscreen gestures while the panel is off: double tap to wake (Power HAL)
PRODUCT_PACKAGES += \
    android.hardware.power-service.spartan \
    SpartanFrameworkOverlay

# Screen-off fingerprint unlock: doze UDFPS sensor (sensors/udfps) fed by the
# touchscreen; SystemUI's doze service shows the fingerprint icon only.
PRODUCT_PACKAGES += \
    libsensors_udfps
PRODUCT_VENDOR_PROPERTIES += \
    vendor.sensors.backends=libssc,iio,udfps
