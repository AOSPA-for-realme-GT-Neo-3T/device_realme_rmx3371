#
# SPDX-FileCopyrightText: The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#

PRODUCT_MAKEFILES := \
    aospa_rmx3371_mainline:$(LOCAL_DIR)/aospa_rmx3371_mainline.mk \
    lineage_rmx3371_mainline:$(LOCAL_DIR)/lineage_rmx3371_mainline.mk

COMMON_LUNCH_CHOICES := \
    aospa_rmx3371_mainline-userdebug \
    aospa_rmx3371_mainline-eng \
    lineage_rmx3371_mainline-userdebug \
    lineage_rmx3371_mainline-eng
