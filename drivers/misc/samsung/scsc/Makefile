# SPDX-License-Identifier: GPL-2.0
# Samsung SCSC (Maxwell WLBT) core and platform interface, from the Samsung
# downstream kernel of the SM-T510 (Exynos 7885/7904); compat/ maps the
# Android/vendor kernel interfaces it uses onto mainline ones.
ccflags-y += -I$(src)/compat -I$(srctree)/include/scsc -include $(src)/compat/scsc_compat_inc.h
ccflags-y += -DCONFIG_SOC_EXYNOS7885 -DMEMDUMP_FILE_FOR_RECOVERY=2
ccflags-y += -DSCSC_SEP_VERSION=10
ccflags-y += -Wno-error -Wno-missing-prototypes -Wno-missing-declarations

obj-$(CONFIG_SCSC_PLATFORM) += scsc_platform_mif.o
scsc_platform_mif-y += platform_mif_module.o platform_mif.o scsc_compat.o

obj-$(CONFIG_SCSC_CORE) += scsc_mx.o
scsc_mx-y += \
	mxlog_transport.o \
	fw_panic_record.o \
	panicmon.o \
	suspendmon.o \
	mxlog.o \
	mxproc.o \
	scsc_service.o \
	scsc_mx_module.o \
	scsc_mx_impl.o \
	mxman.o \
	miframman.o \
	mifmboxman.o \
	mifproc.o \
	mifintrbit.o \
	fwhdr.o \
	fwimage.o \
	cpacket_buffer.o \
	mifstream.o \
	mxmgmt_transport.o \
	gdb_transport.o \
	mx140_file.o

obj-$(CONFIG_SCSC_CM_MX_CLIENT_TEST) += mx_client_test.o
mx_client_test-y += client_test.o
