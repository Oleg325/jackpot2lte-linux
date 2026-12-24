// SPDX-License-Identifier: GPL-2.0
/*
 * RGB notification LED driver for the Samsung S2MU004 IF PMIC.
 *
 * Simple multicolor LED: three channels (R, G, B) on LED1..LED3 with
 * 8-bit current and a 2-bit per-channel enable (1 = always on).
 */

#include <linux/container_of.h>
#include <linux/led-class-multicolor.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

#include <linux/mfd/samsung/core.h>
#include <linux/mfd/samsung/s2mu004.h>

struct s2mu004_rgb {
	struct device *dev;
	struct regmap *regmap;
	struct led_classdev_mc mc;
};

static int s2mu004_rgb_brightness_set(struct led_classdev *cdev,
				      enum led_brightness value)
{
	struct led_classdev_mc *mc = container_of(cdev, struct led_classdev_mc,
						  led_cdev);
	struct s2mu004_rgb *rgb = container_of(mc, struct s2mu004_rgb, mc);
	int i, ret;

	led_mc_calc_color_components(&rgb->mc, value);

	for (i = 0; i < rgb->mc.num_colors; i++) {
		unsigned int br = rgb->mc.subled_info[i].brightness;
		unsigned int shift = (4 - i - 1) * 2;

		ret = regmap_write(rgb->regmap, S2MU004_REG_LED1_CURRENT + i, br);
		if (ret)
			return ret;
		ret = regmap_update_bits(rgb->regmap, S2MU004_REG_LED_EN,
					 3 << shift, br ? 1 << shift : 0);
		if (ret)
			return ret;
	}

	return 0;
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

	rgb->mc.num_colors = ARRAY_SIZE(s2mu004_rgb_subled_info);
	rgb->mc.subled_info = devm_kmemdup(dev, s2mu004_rgb_subled_info,
					   sizeof(s2mu004_rgb_subled_info),
					   GFP_KERNEL);
	if (!rgb->mc.subled_info)
		return -ENOMEM;

	rgb->mc.led_cdev.max_brightness = 255;
	rgb->mc.led_cdev.brightness_set_blocking = s2mu004_rgb_brightness_set;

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
