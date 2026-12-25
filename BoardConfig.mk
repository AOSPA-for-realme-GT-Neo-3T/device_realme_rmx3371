#
# SPDX-FileCopyrightText: The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#
# realme GT Neo 3T (RMX3371, SM8250) on the mainline Linux kernel.
# Modelled on device/xiaomi/mi7150-mainline (LineageOS, Linux 7.2) and the
# stock-kernel RMX3371 tree (partition layout, boot image format, AVB).

USES_DEVICE_REALME_RMX3371_MAINLINE := true
DEVICE_PATH := device/realme/rmx3371_mainline

# Thermal HAL (also set in device.mk): selects the libpm thermal sepolicy in the common board config
TARGET_THERMAL_HAL := linaro-libpm

# Inherit from mainline/qcom-common
include device/mainline/qcom-common/BoardConfigMainlineQcomCommon.mk

# A/B (realme ABL: boot, dtbo, vbmeta, recovery are _a/_b; logical partitions in super)
AB_OTA_UPDATER := true
AB_OTA_PARTITIONS += \
    boot \
    dtbo \
    odm \
    product \
    system \
    system_ext \
    vbmeta \
    vbmeta_system \
    vendor

# Bootloader
TARGET_BOOTLOADER_BOARD_NAME := kona
TARGET_NO_BOOTLOADER := true

# Boot image: header v2, raw Image + dtb, as the realme ABL boots it (proven with fastboot boot).
# The ABL appends its own command line after ours; for androidboot.* the first occurrence wins
# (fs_mgr GetKernelCmdline, read-only ro.boot.* properties), so ours override the ABL values
# (it passes androidboot.boot_devices=soc/1d84000.ufshc and androidboot.fstab_suffix=default).
BOARD_BOOT_HEADER_VERSION := 2
BOARD_KERNEL_BASE := 0x00000000
BOARD_KERNEL_PAGESIZE := 4096
BOARD_MKBOOTIMG_ARGS += --header_version $(BOARD_BOOT_HEADER_VERSION)
BOARD_RAMDISK_USE_LZ4 := true

# No console=ttyMSM0 (MAINLINE_QCOM_KERNEL_PARAMS): nothing is attached to the
# debug UART, and with loglevel=7 every kernel message waited for 115200 baud
# (b12: 75-90 % of the UART busy from 20 to 60 s, every logging process
# throttled). Kernel messages still reach dmesg, tty0 and pstore (ramoops).
BOARD_KERNEL_CMDLINE := \
    androidboot.hardware=rmx3371 \
    androidboot.fstab_suffix=rmx3371 \
    $(MAINLINE_QCOM_SOC_ANDROIDBOOT_PARAMS) \
    $(MAINLINE_COMMON_ANDROIDBOOT_PARAMS) \
    androidboot.selinux=permissive \
    androidboot.insecure_adb=1 \
    firmware_class.path=/vendor/firmware/ \
    log_buf_len=4M \
    loop.max_part=7 \
    printk.devkmsg=on \
    vt.global_cursor_default=0 \
    console=tty0 \
    clk_ignore_unused \
    pd_ignore_unused \
    loglevel=7 \
    audit=0 \
    panic=30 \
    reboot=panic_warm \
    hw_protection=reboot

# SELinux: device policy (rules for the context= mounts in fstab.rmx3371)
BOARD_VENDOR_SEPOLICY_DIRS += $(DEVICE_PATH)/sepolicy/vendor
ifneq ($(wildcard vendor/aospa/sepolicy),)
BOARD_VENDOR_SEPOLICY_DIRS += $(DEVICE_PATH)/sepolicy/aospa
endif

# Double tap to wake: the touch driver's switch, for AOSPA's gesture settings
# (LineageOS uses our Power HAL)
TARGET_TAP_TO_WAKE_NODE := /sys/bus/i2c/devices/13-0038/double_tap_enable

# Display
TARGET_SCREEN_DENSITY := 480

# Filesystem
TARGET_USERIMAGES_USE_EXT4 := true
TARGET_USERIMAGES_USE_F2FS := true
BOARD_USERDATAIMAGE_FILE_SYSTEM_TYPE := f2fs

# Kernel: prebuilt ACK android18-7.3 (Linux 7.3.2), branch rmx3371-ack-7.3 of
# github.com/bibindasb/kernal_sm8250_ack, built as described in BUILD.md. The q6voice and
# MHI modules in prebuilt/modules go to /vendor/lib/modules and are loaded by
# init.rmx3371.rc / init.rmx3371.sdx55.sh; everything else is built in.
BOARD_KERNEL_IMAGE_NAME := Image
TARGET_PREBUILT_KERNEL := $(DEVICE_PATH)/prebuilt/Image
TARGET_KERNEL_MIXED_MODE := false
BOARD_INCLUDE_DTB_IN_BOOTIMG := true
BOARD_PREBUILT_DTBIMAGE_DIR := $(DEVICE_PATH)/prebuilt/dtb
BOARD_PREBUILT_DTBOIMAGE := $(DEVICE_PATH)/prebuilt/dtbo.img
BOARD_INCLUDE_RECOVERY_DTBO := true

# Partitions (sizes from the stock RMX3371 tree / GPT)
BOARD_BOOTIMAGE_PARTITION_SIZE := 100663296
BOARD_DTBOIMG_PARTITION_SIZE := 25165824
BOARD_RECOVERYIMAGE_PARTITION_SIZE := 134217728
BOARD_USERDATAIMAGE_PARTITION_SIZE := 113948700672
BOARD_USES_METADATA_PARTITION := true

BOARD_SUPER_PARTITION_SIZE := 11274289152
BOARD_SUPER_PARTITION_GROUPS := rmx3371_dynamic_partitions
BOARD_RMX3371_DYNAMIC_PARTITIONS_PARTITION_LIST := odm product system system_ext vendor
BOARD_RMX3371_DYNAMIC_PARTITIONS_SIZE := 11270094848

$(foreach p, ODM PRODUCT SYSTEM SYSTEM_EXT VENDOR, \
    $(eval BOARD_$(p)IMAGE_FILE_SYSTEM_TYPE := ext4) \
    $(eval BOARD_$(p)IMAGE_PARTITION_RESERVED_SIZE := 67108864) \
    $(eval TARGET_COPY_OUT_$(p) := $(call to-lower, $(p))))

# Properties
TARGET_PRODUCT_PROP += $(DEVICE_PATH)/properties/product.prop
TARGET_VENDOR_PROP += $(DEVICE_PATH)/properties/vendor.prop

# Recovery
TARGET_RECOVERY_FSTAB := $(DEVICE_PATH)/init/fstab.rmx3371

# Releasetools / build checks: the remoteproc firmware (.mbn) copied below are ELF files
BUILD_BROKEN_ELF_PREBUILT_PRODUCT_COPY_FILES := true

# Verified boot (as the stock RMX3371 tree: vbmeta with verification disabled, flags 3)
BOARD_AVB_ENABLE := true
BOARD_AVB_MAKE_VBMETA_IMAGE_ARGS += --flags 3
BOARD_AVB_VBMETA_SYSTEM := system system_ext product
BOARD_AVB_VBMETA_SYSTEM_KEY_PATH := external/avb/test/data/testkey_rsa4096.pem
BOARD_AVB_VBMETA_SYSTEM_ALGORITHM := SHA256_RSA4096
BOARD_AVB_VBMETA_SYSTEM_ROLLBACK_INDEX := $(PLATFORM_SECURITY_PATCH_TIMESTAMP)
BOARD_AVB_VBMETA_SYSTEM_ROLLBACK_INDEX_LOCATION := 1
