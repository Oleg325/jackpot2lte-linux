# SPDX-License-Identifier: GPL-2.0
# Samsung SCSC (Maxwell) Bluetooth: the BT service and its shared-memory H4
# transport from the Samsung downstream kernel, with a BlueZ hci_dev front end
# (scsc_bluez.c). Built with the core's compat layer.
ccflags-y += -I$(src)/../scsc/compat -I$(srctree)/include/scsc -include $(src)/../scsc/compat/scsc_compat_inc.h
ccflags-y += -DCONFIG_SOC_EXYNOS7885
ccflags-y += -Wno-error -Wno-missing-prototypes -Wno-missing-declarations

obj-$(CONFIG_SCSC_BT) += scsc_bt.o
scsc_bt-y += scsc_bt_module.o scsc_shm.o scsc_avdtp_detect.o scsc_bluez.o
