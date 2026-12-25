#
# SPDX-FileCopyrightText: The LineageOS Project
# SPDX-FileCopyrightText: Paranoid Android
# SPDX-License-Identifier: Apache-2.0
#

# device/qcom/common needs the platform at product level. "qcom" (set again
# by device/mainline/qcom-common's board config) is not a CAF platform, so
# none of the CAF HALs are pulled in.
TARGET_BOARD_PLATFORM := qcom

# Inherit from those products. Most specific first.
$(call inherit-product, $(SRC_TARGET_DIR)/product/core_64_bit_only.mk)
$(call inherit-product, $(SRC_TARGET_DIR)/product/full_base_telephony.mk)

# Inherit from device
$(call inherit-product, device/realme/spartan/device.mk)

# Inherit from the AOSPA configuration.
$(call inherit-product, vendor/aospa/target/product/aospa-target.mk)

# AOSPA declares face unlock on every device. Android's face service then waits for this
# helper before it does anything else, and asks for it every second until it appears.
PRODUCT_PACKAGES += \
    com.android.hardware.biometrics.face.virtual

# SystemUI is patched to show the light for the fingerprint sensor together with a dim layer, and
# the kernel switches the panel's high brightness mode with that frame.
PRODUCT_VENDOR_PROPERTIES += \
    ro.vendor.spartan.frame_light=true

PRODUCT_NAME := aospa_spartan
PRODUCT_DEVICE := spartan
PRODUCT_BRAND := realme
PRODUCT_MANUFACTURER := realme
PRODUCT_MODEL := RMX3371
PRODUCT_GMS_CLIENTID_BASE := android-realme

# Boot animation resolution.
TARGET_BOOT_ANIMATION_RES := 1080
