// SPDX-License-Identifier: GPL-2.0
/*
 * Downstream kernel interfaces used by the SCSC platform code, on mainline:
 * the PMU through its syscon regmap, and the "shared external regulator"
 * request (on the Wi-Fi-only SM-T510 there is no CP to negotiate it with, so
 * only the PMU option bit is kept).
 */
#include <linux/mfd/syscon.h>
#include <linux/regmap.h>
#include <linux/mutex.h>
#include <soc/samsung/exynos-pmu.h>

#define EXT_REGULATOR_SHARED_OPTION	0x3648

static struct regmap *scsc_pmu_regmap(void)
{
	static struct regmap *map;

	if (IS_ERR_OR_NULL(map))
		map = syscon_regmap_lookup_by_compatible("samsung,exynos7885-pmu");
	return map;
}

int exynos_pmu_read(unsigned int offset, unsigned int *val)
{
	struct regmap *map = scsc_pmu_regmap();

	return IS_ERR(map) ? PTR_ERR(map) : regmap_read(map, offset, val);
}

int exynos_pmu_write(unsigned int offset, unsigned int val)
{
	struct regmap *map = scsc_pmu_regmap();

	return IS_ERR(map) ? PTR_ERR(map) : regmap_write(map, offset, val);
}

int exynos_pmu_update(unsigned int offset, unsigned int mask, unsigned int val)
{
	struct regmap *map = scsc_pmu_regmap();

	return IS_ERR(map) ? PTR_ERR(map) : regmap_update_bits(map, offset, mask, val);
}

/* only called around the WLBT reset release, in process context */
static DEFINE_MUTEX(shared_reg_lock);
static int shared_reg_users;

int exynos_pmu_shared_reg_enable(void)
{
	mutex_lock(&shared_reg_lock);
	if (!shared_reg_users++)
		exynos_pmu_update(EXT_REGULATOR_SHARED_OPTION, 0x4, 0x4);
	mutex_unlock(&shared_reg_lock);
	return 0;
}

void exynos_pmu_shared_reg_disable(void)
{
	mutex_lock(&shared_reg_lock);
	if (shared_reg_users && !--shared_reg_users)
		exynos_pmu_update(EXT_REGULATOR_SHARED_OPTION, 0x4, 0x0);
	mutex_unlock(&shared_reg_lock);
}
