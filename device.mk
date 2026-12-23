#
# Copyright (C) 2022 The Android Open Source Project
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#

# Dynamic partitions
PRODUCT_USE_DYNAMIC_PARTITIONS := true

TARGET_S5E8535_COMMON := true

# fastbootd
PRODUCT_PACKAGES += \
    fastbootd \
    android.hardware.fastboot@1.1-impl-mock \
    android.hardware.boot@1.2-impl \
    android.hardware.boot@1.2-impl.recovery \
    android.hardware.boot@1.2-service

# EROFS utils & logd task profiles (needed when AERA_INCLUDE_CRYPTO is unset)
PRODUCT_PACKAGES += \
    mkfs.erofs.recovery \
    dump.erofs.recovery \
    fsck.erofs.recovery \
    task_profiles.json \
    android.hardware.security.secureclock-V1-ndk

# Use cold reboot (reboot,fastboot) for fastbootd instead of live-switch
PRODUCT_PROPERTY_OVERRIDES += \
    ro.aera.fastbootd_reboot=1

# ThermalGuard & Exynos mobile data provider
PRODUCT_SOONG_NAMESPACES += device/samsung/s5e8535-common
PRODUCT_PACKAGES += \
    aera_thermal_guard \
    aera-cellular-provider