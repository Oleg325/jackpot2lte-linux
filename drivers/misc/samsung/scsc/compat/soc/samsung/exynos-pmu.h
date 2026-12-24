/* SPDX-License-Identifier: GPL-2.0 */
/* exynos_pmu_*() of the downstream kernel, on the mainline PMU syscon */
#ifndef _SCSC_COMPAT_EXYNOS_PMU_H
#define _SCSC_COMPAT_EXYNOS_PMU_H

int exynos_pmu_read(unsigned int offset, unsigned int *val);
int exynos_pmu_write(unsigned int offset, unsigned int val);
int exynos_pmu_update(unsigned int offset, unsigned int mask, unsigned int val);
int exynos_pmu_shared_reg_enable(void);
void exynos_pmu_shared_reg_disable(void);

#endif
