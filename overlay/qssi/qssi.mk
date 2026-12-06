#
# Copyright (C) 2022 The LineageOS Project
#
# SPDX-License-Identifier: Apache-2.0
#

ifneq ($(TARGET_IS_TABLET),true)
PRODUCT_PACKAGES += \
    CarrierConfigResCommon
endif

PRODUCT_PACKAGES += \
    FrameworksResCommon \
    OPlusWifiResCommon \
    SystemUIResCommon \
    TelephonyResCommon \
    WifiResCommon

PRODUCT_SOONG_NAMESPACES += \
    $(LOCAL_PATH)
