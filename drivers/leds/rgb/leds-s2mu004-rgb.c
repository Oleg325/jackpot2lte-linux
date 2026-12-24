// SPDX-License-Identifier: GPL-2.0
/*
 * RGB notification LED driver for the Samsung S2MU004 IF PMIC.
 *
 * Three channels (R, G, B) on LED1..LED3 with 8-bit current, a 2-bit
 * per-channel mode (off, always on, blink), ramp-up/ramp-down times and
 * on/off blink durations. Hardware patterns are exposed through the
 * standard LED pattern trigger and hardware blink through blink_set().
 */

#include <linux/container_of.h>
#include <linux/led-class-multicolor.h>
#include <linux/math.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

#include <linux/mfd/samsung/core.h>
#include <linux/mfd/samsung/s2mu004.h>

struct s2mu004_rgb {
	struct device *dev;
	struct regmap *regmap;
	struct led_classdev_mc mc;
	struct mutex lock;
	u8 ramp_up;
	u8 ramp_dn;
	u8 stay_hi;
	u8 stay_lo;
};

static struct s2mu004_rgb *to_s2mu004_rgb(struct led_classdev *cdev)
{
	return container_of(container_of(cdev, struct led_classdev_mc, led_cdev),
			    struct s2mu004_rgb, mc);
}

/* Timing values in milliseconds, indexed by the 4-bit register fields. */
static const u32 s2mu004_rgb_lut_ramp[] = {
	0, 100, 200, 300, 400, 500, 600, 700,
	800, 900, 1000, 1100, 1200, 1300, 1400, 1500,
};

static const u32 s2mu004_rgb_lut_stay_hi[] = {
	100, 200, 300, 400, 500, 750, 1000, 1250,
	1500, 1750, 2000, 2250, 2500, 2750, 3000, 3250,
};

static const u32 s2mu004_rgb_lut_stay_lo[] = {
	0, 500, 1000, 1500, 2000, 2500, 3000, 3500,
	4000, 4500, 5000, 6000, 7000, 8000, 10000, 12000,
};

static int s2mu004_rgb_lut_get_closest(const u32 *lut, size_t len,
				       u32 duration)
{
	u32 closest_distance = abs(duration - lut[0]);
	size_t closest_index = 0;
	int lo = 0, hi = len - 1;

	if (len >= 2 && duration > lut[len - 1] +
	    (lut[len - 1] - lut[len - 2]) / 2)
		return -EINVAL;

	while (lo <= hi) {
		int mid = lo + (hi - lo) / 2;

		if (duration < lut[mid])
			hi = mid - 1;
		else
			lo = mid + 1;

		if (abs(duration - lut[mid]) < closest_distance) {
			closest_distance = abs(duration - lut[mid]);
			closest_index = mid;
		}
	}

	return closest_index;
}

/* Program all channels from subled_info and the current timing state. */
static int s2mu004_rgb_apply(struct s2mu004_rgb *rgb, bool blink)
{
	unsigned int ramp = S2MU004_LED_RAMP_UP(rgb->ramp_up) |
			    S2MU004_LED_RAMP_DN(rgb->ramp_dn);
	unsigned int dur = S2MU004_LED_STAY_HI(rgb->stay_hi) |
			   S2MU004_LED_STAY_LO(rgb->stay_lo);
	unsigned int en = 0, en_mask = 0;
	int i, ret;

	for (i = 0; i < rgb->mc.num_colors; i++) {
		unsigned int br = rgb->mc.subled_info[i].brightness;

		ret = regmap_write(rgb->regmap,
				   S2MU004_REG_LED1_CURRENT + i, br);
		if (ret)
			return ret;
		ret = regmap_write(rgb->regmap, S2MU004_LED_RAMP(i), ramp);
		if (ret)
			return ret;
		ret = regmap_write(rgb->regmap, S2MU004_LED_DUR(i), dur);
		if (ret)
			return ret;

		en_mask |= S2MU004_LED_EN_MASK(i);
		if (br) {
			en |= blink ? S2MU004_LED_EN_BLINK(i) :
				      S2MU004_LED_EN_ON(i);
		}
	}

	return regmap_update_bits(rgb->regmap, S2MU004_REG_LED_EN,
				  en_mask, en);
}

static int s2mu004_rgb_off(struct s2mu004_rgb *rgb)
{
	unsigned int en_mask = 0;
	int i, ret;

	rgb->ramp_up = 0;
	rgb->ramp_dn = 0;
	rgb->stay_hi = 0;
	rgb->stay_lo = 0;

	for (i = 0; i < rgb->mc.num_colors; i++) {
		en_mask |= S2MU004_LED_EN_MASK(i);
		ret = regmap_write(rgb->regmap, S2MU004_LED_RAMP(i), 0);
		if (ret)
			return ret;
		ret = regmap_write(rgb->regmap, S2MU004_LED_DUR(i), 0);
		if (ret)
			return ret;
	}

	return regmap_update_bits(rgb->regmap, S2MU004_REG_LED_EN,
				  en_mask, 0);
}

static int s2mu004_rgb_brightness_set(struct led_classdev *cdev,
				      enum led_brightness value)
{
	struct s2mu004_rgb *rgb = to_s2mu004_rgb(cdev);
	int ret;

	mutex_lock(&rgb->lock);

	if (!value) {
		ret = s2mu004_rgb_off(rgb);
	} else {
		rgb->ramp_up = 0;
		rgb->ramp_dn = 0;
		rgb->stay_hi = 0;
		rgb->stay_lo = 0;
		led_mc_calc_color_components(&rgb->mc, value);
		ret = s2mu004_rgb_apply(rgb, false);
	}

	mutex_unlock(&rgb->lock);

	return ret;
}

static int s2mu004_rgb_blink_set(struct led_classdev *cdev,
				 unsigned long *delay_on,
				 unsigned long *delay_off)
{
	struct s2mu004_rgb *rgb = to_s2mu004_rgb(cdev);
	unsigned int brightness;
	int hi, lo, ret;

	if (!*delay_on && !*delay_off) {
		*delay_on = 500;
		*delay_off = 500;
	}
	if (!*delay_on) {
		ret = s2mu004_rgb_brightness_set(cdev, LED_OFF);
		return ret;
	}

	brightness = cdev->brightness ?: cdev->blink_brightness ?: cdev->max_brightness;

	if (!*delay_off) {
		mutex_lock(&rgb->lock);
		rgb->ramp_up = 0;
		rgb->ramp_dn = 0;
		rgb->stay_hi = 0;
		rgb->stay_lo = 0;
		led_mc_calc_color_components(&rgb->mc, brightness);
		ret = s2mu004_rgb_apply(rgb, false);
		mutex_unlock(&rgb->lock);
		return ret;
	}

	hi = s2mu004_rgb_lut_get_closest(s2mu004_rgb_lut_stay_hi,
					 ARRAY_SIZE(s2mu004_rgb_lut_stay_hi),
					 *delay_on);
	lo = s2mu004_rgb_lut_get_closest(s2mu004_rgb_lut_stay_lo,
					 ARRAY_SIZE(s2mu004_rgb_lut_stay_lo),
					 *delay_off);
	if (hi < 0 || lo < 0 || !lo)
		return -EOPNOTSUPP;

	mutex_lock(&rgb->lock);
	rgb->ramp_up = 0;
	rgb->ramp_dn = 0;
	rgb->stay_hi = hi;
	rgb->stay_lo = lo;
	led_mc_calc_color_components(&rgb->mc, brightness);
	ret = s2mu004_rgb_apply(rgb, true);
	if (!ret) {
		*delay_on = s2mu004_rgb_lut_stay_hi[hi];
		*delay_off = s2mu004_rgb_lut_stay_lo[lo];
	}
	mutex_unlock(&rgb->lock);

	return ret;
}

static int s2mu004_rgb_pattern_set(struct led_classdev *cdev,
				   struct led_pattern *pattern, u32 len,
				   int repeat)
{
	struct s2mu004_rgb *rgb = to_s2mu004_rgb(cdev);
	u32 time_hi = 0, time_lo = 0;
	int brightness_peak = 0;
	bool ramp_up_en = false, ramp_dn_en = false;
	int ret;

	/* Only indefinitely looping patterns are supported. */
	if (repeat != -1)
		return -EINVAL;
	if (len < 2)
		return -EINVAL;

	for (u32 i = 0; i < len; i++) {
		int brightness = pattern[i].brightness;
		u32 delta_t = pattern[i].delta_t;

		if (brightness) {
			if (brightness_peak && brightness_peak != brightness)
				return -EINVAL;
			brightness_peak = brightness;
			time_hi += delta_t;
			ramp_dn_en = !!delta_t;
		} else {
			time_lo += delta_t;
			ramp_up_en = !!delta_t;
		}
	}

	mutex_lock(&rgb->lock);

	rgb->ramp_up = 0;
	rgb->ramp_dn = 0;

	if (ramp_up_en) {
		ret = s2mu004_rgb_lut_get_closest(s2mu004_rgb_lut_ramp,
						  ARRAY_SIZE(s2mu004_rgb_lut_ramp),
						  time_hi / 3);
		if (ret < 0)
			goto err;
		rgb->ramp_up = ret;
	}
	if (ramp_dn_en) {
		ret = s2mu004_rgb_lut_get_closest(s2mu004_rgb_lut_ramp,
						  ARRAY_SIZE(s2mu004_rgb_lut_ramp),
						  time_hi / 3);
		if (ret < 0)
			goto err;
		rgb->ramp_dn = ret;
	}

	time_hi -= min(time_hi, s2mu004_rgb_lut_ramp[rgb->ramp_up]);
	time_hi -= min(time_hi, s2mu004_rgb_lut_ramp[rgb->ramp_dn]);

	ret = s2mu004_rgb_lut_get_closest(s2mu004_rgb_lut_stay_hi,
					  ARRAY_SIZE(s2mu004_rgb_lut_stay_hi),
					  time_hi);
	if (ret < 0)
		goto err;
	rgb->stay_hi = ret;

	if (time_lo) {
		ret = s2mu004_rgb_lut_get_closest(s2mu004_rgb_lut_stay_lo,
						  ARRAY_SIZE(s2mu004_rgb_lut_stay_lo),
						  time_lo);
		if (ret < 0)
			goto err;
		rgb->stay_lo = ret;
	} else {
		rgb->stay_lo = 0;
	}

	led_mc_calc_color_components(&rgb->mc, brightness_peak);
	ret = s2mu004_rgb_apply(rgb, rgb->stay_lo || rgb->ramp_up ||
			     rgb->ramp_dn);
	if (ret)
		goto err;

	mutex_unlock(&rgb->lock);
	return 0;

err:
	rgb->ramp_up = 0;
	rgb->ramp_dn = 0;
	rgb->stay_hi = 0;
	rgb->stay_lo = 0;
	mutex_unlock(&rgb->lock);
	return ret;
}

static int s2mu004_rgb_pattern_clear(struct led_classdev *cdev)
{
	struct s2mu004_rgb *rgb = to_s2mu004_rgb(cdev);
	int ret;

	mutex_lock(&rgb->lock);
	ret = s2mu004_rgb_off(rgb);
	mutex_unlock(&rgb->lock);

	return ret;
}

static const struct mc_subled s2mu004_rgb_subled_info[] = {
	{ .channel = 0, .color_index = LED_COLOR_ID_RED },
	{ .channel = 1, .color_index = LED_COLOR_ID_GREEN },
	{ .channel = 2, .color_index = LED_COLOR_ID_BLUE },
};

static int s2mu004_rgb_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct sec_pmic_dev *pmic = dev_get_drvdata(dev->parent);
	struct s2mu004_rgb *rgb;
	struct led_init_data init_data = {};
	int ret;

	if (!pmic || !pmic->regmap_pmic)
		return dev_err_probe(dev, -ENODEV, "no parent PMIC regmap\n");

	rgb = devm_kzalloc(dev, sizeof(*rgb), GFP_KERNEL);
	if (!rgb)
		return -ENOMEM;

	rgb->dev = dev;
	rgb->regmap = pmic->regmap_pmic;

	ret = devm_mutex_init(dev, &rgb->lock);
	if (ret)
		return ret;

	rgb->mc.num_colors = ARRAY_SIZE(s2mu004_rgb_subled_info);
	rgb->mc.subled_info = devm_kmemdup(dev, s2mu004_rgb_subled_info,
					   sizeof(s2mu004_rgb_subled_info),
					   GFP_KERNEL);
	if (!rgb->mc.subled_info)
		return -ENOMEM;

	rgb->mc.led_cdev.max_brightness = 255;
	rgb->mc.led_cdev.brightness_set_blocking = s2mu004_rgb_brightness_set;
	rgb->mc.led_cdev.blink_set = s2mu004_rgb_blink_set;
	rgb->mc.led_cdev.pattern_set = s2mu004_rgb_pattern_set;
	rgb->mc.led_cdev.pattern_clear = s2mu004_rgb_pattern_clear;

	/* Leave the LED dark until userspace configures a trigger/color. */
	mutex_lock(&rgb->lock);
	s2mu004_rgb_off(rgb);
	mutex_unlock(&rgb->lock);

	init_data.devicename = "s2mu004";
	init_data.default_label = "rgb";
	init_data.fwnode = of_fwnode_handle(dev->of_node);
	ret = devm_led_classdev_multicolor_register_ext(dev, &rgb->mc, &init_data);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register RGB LED\n");

	return 0;
}

static const struct platform_device_id s2mu004_rgb_id[] = {
	{ "s2mu004-rgb" },
	{ }
};
MODULE_DEVICE_TABLE(platform, s2mu004_rgb_id);

static const struct of_device_id s2mu004_rgb_of_match[] = {
	{ .compatible = "samsung,s2mu004-rgb" },
	{ }
};
MODULE_DEVICE_TABLE(of, s2mu004_rgb_of_match);

static struct platform_driver s2mu004_rgb_driver = {
	.driver = {
		.name = "s2mu004-rgb",
		.of_match_table = s2mu004_rgb_of_match,
	},
	.probe = s2mu004_rgb_probe,
	.id_table = s2mu004_rgb_id,
};
module_platform_driver(s2mu004_rgb_driver);

MODULE_DESCRIPTION("Samsung S2MU004 RGB LED driver");
MODULE_LICENSE("GPL");
