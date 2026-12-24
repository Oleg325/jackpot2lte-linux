/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Included before every SCSC source file: headers and helpers the 4.4-era
 * code got implicitly or that changed name since.
 */
#ifndef _SCSC_COMPAT_INC_H
#define _SCSC_COMPAT_INC_H

#include <linux/bitmap.h>
#include <linux/device.h>
#include <linux/namei.h>
#include <linux/proc_fs.h>
#include <linux/sched/clock.h>
#include <linux/string.h>
#include <linux/timer.h>
#include <linux/version.h>
#include <linux/vmalloc.h>
#include <linux/arm-smccc.h>

/* little endian: the bitmap layout already is the LE one */
#define bitmap_copy_le(dst, src, nbits)	bitmap_copy((unsigned long *)(dst), \
						    (const unsigned long *)(src), nbits)
#define strlcpy(dst, src, size)		strscpy(dst, src, size)
#define PDE_DATA(inode)			pde_data(inode)
#define devm_ioremap_nocache		devm_ioremap
#define ioremap_nocache			ioremap

/* exynos_smc() of the downstream kernel: an SMC32 call to the secure monitor */
static inline int exynos_smc(unsigned long cmd, unsigned long arg1,
			     unsigned long arg2, unsigned long arg3)
{
	struct arm_smccc_res res;

	arm_smccc_smc(cmd, arg1, arg2, arg3, 0, 0, 0, 0, &res);
	return (int)res.a0;
}

/* struct timeval left the kernel API */
#define timeval				__kernel_old_timeval
#define ns_to_timeval			ns_to_kernel_old_timeval

#endif
