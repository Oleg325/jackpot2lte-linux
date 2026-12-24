# SPDX-License-Identifier: GPL-2.0
# Samsung SCSC Wi-Fi (cfg80211) driver, from the Samsung downstream kernel of
# the SM-T510; built as a plain Linux STA/AP driver (no Android extensions).
# Kernel interfaces that changed since 4.4 are mapped by
# drivers/misc/samsung/scsc/compat/scsc_compat_inc.h and wlan_compat.h.

obj-$(CONFIG_SCSC_WLAN) += scsc_wlan.o

scsc_wlan-y += hip4.o mbulk.o
scsc_wlan-$(CONFIG_SCSC_WLAN_HIP4_PROFILING) += hip4_sampler.o

# upper driver
scsc_wlan-y += dev.o cfg80211_ops.o netif.o rx.o tx.o ba.o
# SAPs
scsc_wlan-y += sap_mlme.o sap_ma.o sap_dbg.o sap_test.o
# common
scsc_wlan-y += mib.o mib_text_convert.o debug.o debug_frame.o procfs.o mgt.o \
	       mlme.o udi.o log_clients.o src_sink.o fw_test.o cac.o \
	       scsc_wifi_fcq.o ioctl.o wakelock.o
# hardware
scsc_wlan-y += hip.o cm_if.o

scsc_wlan-$(CONFIG_SCSC_WLAN_GSCAN_ENABLE) += nl80211_vendor.o
ccflags-$(CONFIG_SCSC_WLAN_GSCAN_ENABLE) += -DCONFIG_SCSC_WLAN_GSCAN_ENABLE
ccflags-$(CONFIG_SCSC_WLAN_KEY_MGMT_OFFLOAD) += -DCONFIG_SCSC_WLAN_KEY_MGMT_OFFLOAD

ccflags-y += -I$(srctree)/drivers/misc/samsung/scsc -I$(srctree)/drivers/misc/samsung/scsc/compat
ccflags-y += -I$(srctree)/include/scsc -I$(src)
ccflags-y += -include $(srctree)/drivers/misc/samsung/scsc/compat/scsc_compat_inc.h
ccflags-y += -include $(src)/wlan_compat.h

ccflags-$(CONFIG_SCSC_WLAN_DEBUG) += -DCONFIG_SCSC_WLAN_DEBUG
ccflags-$(CONFIG_SCSC_WLAN_HIP_PSCHED_AMSDU) += -DCONFIG_SCSC_WLAN_HIP_PSCHED_AMSDU
ccflags-$(CONFIG_SCSC_WLAN_HIP_SUPPORT_SCATTER_GATHER_API) += -DCONFIG_SCSC_WLAN_HIP_SUPPORT_SCATTER_GATHER_API
ccflags-y += -DCONFIG_SCSC_WLAN_MAX_INTERFACES=$(CONFIG_SCSC_WLAN_MAX_INTERFACES)
ccflags-$(CONFIG_SCSC_WLAN_ANDROID) += -DCONFIG_SCSC_WLAN_ANDROID

ccflags-y += -DCONFIG_SOC_EXYNOS7885 -DSCSC_SEP_VERSION=11
ccflags-y += -Wno-error -Wno-missing-prototypes -Wno-missing-declarations
