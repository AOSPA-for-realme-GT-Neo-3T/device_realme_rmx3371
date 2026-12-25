#
# SPDX-FileCopyrightText: The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#

PRODUCT_MAKEFILES := \
    aospa_spartan:$(LOCAL_DIR)/aospa_spartan.mk \
    lineage_spartan:$(LOCAL_DIR)/lineage_spartan.mk

COMMON_LUNCH_CHOICES := \
    aospa_spartan-userdebug \
    aospa_spartan-eng \
    lineage_spartan-userdebug \
    lineage_spartan-eng
