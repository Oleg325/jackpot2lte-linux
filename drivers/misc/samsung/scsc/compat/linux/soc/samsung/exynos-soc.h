/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SCSC_COMPAT_EXYNOS_SOC_H
#define _SCSC_COMPAT_EXYNOS_SOC_H
/*
 * downstream SoC id: printed by the WLBT platform code; unique_id seeds the
 * wlan fallback MAC when /efs/wifi/.mac.info is missing (left 0 here)
 */
static const struct {
	unsigned int product_id;
	unsigned int revision;
	unsigned long long unique_id;
} exynos_soc_info = { 0xe7885000, 0, 0 };
#endif
