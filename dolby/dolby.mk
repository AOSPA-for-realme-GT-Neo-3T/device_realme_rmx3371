#
# SPDX-License-Identifier: Apache-2.0
#
# Dolby Atmos: effect library and its service (vendor/realme/spartan/dolby), settings app of AOSPA (app/, from
# hardware_xiaomi, branch calcite). The legacy effect HAL loads the library, /odm/etc/audio_effects.xml comes first there.
DOLBY_PATH := device/realme/spartan/dolby

PRODUCT_PACKAGES += \
    SpartanDolby \
    android.hidl.manager.spartan.xml \
    hwservicemanager \
    init.spartan.dolby.rc \
    libdapparamstorage \
    libdlbdsservice \
    libdlbpreg \
    libsqlite.vendor \
    libstagefright_foundation-v33.vendor \
    libswdap \
    libxml2.vendor \
    vendor.dolby.hardware.dms@2.0 \
    vendor.dolby.hardware.dms@2.0-impl \
    vendor.dolby.hardware.dms@2.0-service \
    vendor.dolby.hardware.dms@2.0-service.xml

PRODUCT_COPY_FILES += \
    $(DOLBY_PATH)/audio_effects.xml:$(TARGET_COPY_OUT_ODM)/etc/audio_effects.xml \
    $(call find-copy-subdir-files,*.xml,vendor/realme/spartan/dolby/etc/,$(TARGET_COPY_OUT_VENDOR)/etc/dolby)

PRODUCT_VENDOR_PROPERTIES += \
    ro.vendor.dolby.dax.version=DAX3_3.7.0.8_r1

DEVICE_FRAMEWORK_COMPATIBILITY_MATRIX_FILE += $(DOLBY_PATH)/dolby_framework_matrix.xml

# The libraries are made for memory pages of 4 KB, which the kernel of this phone uses
PRODUCT_CHECK_PREBUILT_MAX_PAGE_SIZE := false
