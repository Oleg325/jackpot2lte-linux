// SPDX-License-Identifier: GPL-2.0
/*
 * Battery Fuel Gauge Driver for Samsung S2MU005 PMIC.
 *
 * Copyright (C) 2015 Samsung Electronics
 * Copyright (C) 2023 Yassine Oudjana <y.oudjana@protonmail.com>
 * Copyright (C) 2025 Kaustabh Chakraborty <kauschluss@disroot.org>
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/math64.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/thermal.h>
#include <linux/units.h>

#define S2MU005_FG_REG_STATUS		0x00
#define S2MU005_FG_REG_IRQ		0x02
#define S2MU005_FG_REG_RVBAT		0x04
#define S2MU005_FG_REG_RCURCC		0x06
#define S2MU005_FG_REG_RSOC		0x08
#define S2MU005_FG_REG_MONOUT		0x0a
#define S2MU005_FG_REG_MONOUTSEL	0x0c
#define S2MU005_FG_REG_RBATCAP		0x0e
#define S2MU005_FG_REG_RZADJ		0x12
#define S2MU005_FG_REG_RBATZ0		0x16
#define S2MU005_FG_REG_RBATZ1		0x18
#define S2MU005_FG_REG_IRQLVL		0x1a
#define S2MU005_FG_REG_START		0x1e

#define S2MU005_FG_IRQ_STATUS			GENMASK(7, 0)

#define S2MU005_FG_MONOUTSEL_TEMPERATURE	0x10
#define S2MU005_FG_MONOUTSEL_AVGCURRENT		0x26
#define S2MU005_FG_MONOUTSEL_AVGVOLTAGE		0x27

struct s2mu005_fg {
	struct device *dev;
	struct regmap *regmap;
	struct power_supply *psy;
	struct mutex monout_mutex;
	bool has_monout;
	/* thermal zone of the battery thermistor; NULL when the board has none */
	const char *temp_zone;
	/* charge_control_{start,end}_threshold, in per cent */
	int start_threshold;
	int end_threshold;
	/* battery design data from the monitored simple-battery node */
	int charge_full_uah;
	int charge_full_design_uah;
	int energy_full_uwh;
	int energy_full_design_uwh;
	int technology;
};

static const struct regmap_config s2mu005_fg_regmap_config = {
	.reg_bits = 8,
	.val_bits = 16,
	.val_format_endian = REGMAP_ENDIAN_LITTLE,
};

static irqreturn_t s2mu005_handle_irq(int irq, void *data)
{
	struct s2mu005_fg *priv = data;

	/* acknowledge the alert, the mask byte above it stays */
	regmap_update_bits(priv->regmap, S2MU005_FG_REG_IRQ, S2MU005_FG_IRQ_STATUS, 0);

	msleep(100);
	power_supply_changed(priv->psy);

	return IRQ_HANDLED;
}

static int s2mu005_fg_get_voltage_now(struct s2mu005_fg *priv, int *value)
{
	struct regmap *regmap = priv->regmap;
	u32 val;
	int ret;

	ret = regmap_read(regmap, S2MU005_FG_REG_RVBAT, &val);
	if (ret < 0) {
		dev_err(priv->dev, "failed to read voltage register (%d)\n", ret);
		return ret;
	}

	*value = (val * MICRO) >> 13;

	return 0;
}

static int s2mu005_fg_get_voltage_avg(struct s2mu005_fg *priv, int *value)
{
	struct regmap *regmap = priv->regmap;
	u32 val;
	int ret;

	mutex_lock(&priv->monout_mutex);

	ret = regmap_write(regmap, S2MU005_FG_REG_MONOUTSEL,
			   S2MU005_FG_MONOUTSEL_AVGVOLTAGE);
	if (ret < 0) {
		dev_err(priv->dev, "failed to enable average voltage monitoring (%d)\n",
			ret);
		goto unlock;
	}

	ret = regmap_read(regmap, S2MU005_FG_REG_MONOUT, &val);
	if (ret < 0) {
		dev_err(priv->dev, "failed to read current register (%d)\n", ret);
		goto unlock;
	}

	*value = (val * MICRO) >> 12;

unlock:
	mutex_unlock(&priv->monout_mutex);

	return ret;
}
static int s2mu005_fg_get_current_now(struct s2mu005_fg *priv, int *value)
{
	struct regmap *regmap = priv->regmap;
	u32 val;
	int ret;

	ret = regmap_read(regmap, S2MU005_FG_REG_RCURCC, &val);
	if (ret < 0) {
		dev_err(priv->dev, "failed to read current register (%d)\n", ret);
		return ret;
	}

	*value = -((s16)val * MICRO) >> 12;

	return 0;
}

static int s2mu005_fg_get_current_avg(struct s2mu005_fg *priv, int *value)
{
	struct regmap *regmap = priv->regmap;
	u32 val;
	int ret;

	mutex_lock(&priv->monout_mutex);

	ret = regmap_write(regmap, S2MU005_FG_REG_MONOUTSEL,
			   S2MU005_FG_MONOUTSEL_AVGCURRENT);
	if (ret < 0) {
		dev_err(priv->dev, "failed to enable average current monitoring (%d)\n",
			ret);
		goto unlock;
	}

	ret = regmap_read(regmap, S2MU005_FG_REG_MONOUT, &val);
	if (ret < 0) {
		dev_err(priv->dev, "failed to read current register (%d)\n", ret);
		goto unlock;
	}

	*value = -((s16)val * MICRO) >> 12;

unlock:
	mutex_unlock(&priv->monout_mutex);

	return ret;
}

static int s2mu005_fg_get_capacity(struct s2mu005_fg *priv, int *value)
{
	struct regmap *regmap = priv->regmap;
	u32 val;
	int ret;

	ret = regmap_read(regmap, S2MU005_FG_REG_RSOC, &val);
	if (ret < 0) {
		dev_err(priv->dev, "failed to read capacity register (%d)\n", ret);
		return ret;
	}

	*value = (val * CENTI) >> 14;

	return 0;
}

/* the gauge's own sensor, inside the PMIC: 1/256 degC, two's complement */
static int s2mu005_fg_get_temp_ambient(struct s2mu005_fg *priv, int *value)
{
	u32 val;
	int ret;

	if (!priv->has_monout)
		return -ENODATA;

	mutex_lock(&priv->monout_mutex);

	ret = regmap_write(priv->regmap, S2MU005_FG_REG_MONOUTSEL,
			   S2MU005_FG_MONOUTSEL_TEMPERATURE);
	if (!ret)
		ret = regmap_read(priv->regmap, S2MU005_FG_REG_MONOUT, &val);

	mutex_unlock(&priv->monout_mutex);

	if (ret < 0) {
		dev_err(priv->dev, "failed to read temperature (%d)\n", ret);
		return ret;
	}

	/* tenths of a degree */
	*value = (s16)val * 10 / 256;

	return 0;
}

static int s2mu005_fg_get_temp(struct s2mu005_fg *priv, int *value)
{
	struct thermal_zone_device *tz;
	int ret, mdeg;

	if (!priv->temp_zone)
		return -ENODATA;

	/*
	 * Looked up on each read, not at probe: the gauge must not wait for
	 * the sensor, and the zone may come later or not at all.
	 */
	tz = thermal_zone_get_zone_by_name(priv->temp_zone);
	if (IS_ERR(tz))
		return -ENODATA;

	ret = thermal_zone_get_temp(tz, &mdeg);
	if (ret < 0)
		return ret;

	*value = mdeg / 100;

	return 0;
}

static int s2mu005_fg_get_status(struct s2mu005_fg *priv, int *value)
{
	union power_supply_propval chg;
	int current_now, current_avg = -1, capacity;
	int ret;

	/*
	 * The charger knows when it holds charging off (temperature, charge
	 * thresholds) or has finished; the current alone would say
	 * discharging then.
	 */
	if (!power_supply_get_property_from_supplier(priv->psy,
						     POWER_SUPPLY_PROP_STATUS, &chg) &&
	    (chg.intval == POWER_SUPPLY_STATUS_NOT_CHARGING ||
	     chg.intval == POWER_SUPPLY_STATUS_FULL)) {
		*value = chg.intval;
		return 0;
	}

	ret = s2mu005_fg_get_current_now(priv, &current_now);
	if (ret < 0)
		return ret;

	if (priv->has_monout) {
		ret = s2mu005_fg_get_current_avg(priv, &current_avg);
		if (ret < 0)
			return ret;
	}

	/*
	 * Verify both current values reported to reduce inaccuracies due to
	 * internal hysteresis.
	 */
	if (current_now < 0 && current_avg < 0) {
		*value = POWER_SUPPLY_STATUS_DISCHARGING;
	} else if (current_now == 0) {
		*value = POWER_SUPPLY_STATUS_NOT_CHARGING;
	} else {
		*value = POWER_SUPPLY_STATUS_CHARGING;

		ret = s2mu005_fg_get_capacity(priv, &capacity);
		if (!ret && capacity > 98)
			*value = POWER_SUPPLY_STATUS_FULL;
		return ret;
	}

	return 0;
}

static int s2mu005_fg_get_charge_counter(struct s2mu005_fg *priv, int *value)
{
	int capacity, ret;

	ret = s2mu005_fg_get_capacity(priv, &capacity);
	if (ret)
		return ret;

	*value = (s64)priv->charge_full_uah * capacity / 100;

	return 0;
}

static int s2mu005_fg_get_energy_now(struct s2mu005_fg *priv, int *value)
{
	int capacity, ret;

	ret = s2mu005_fg_get_capacity(priv, &capacity);
	if (ret)
		return ret;

	*value = (s64)priv->energy_full_uwh * capacity / 100;

	return 0;
}

static int s2mu005_fg_get_time_to_full(struct s2mu005_fg *priv, int *value)
{
	s64 remaining_uah;
	int capacity, current_avg, status, ret;

	ret = s2mu005_fg_get_status(priv, &status);
	if (ret)
		return ret;
	if (status != POWER_SUPPLY_STATUS_CHARGING)
		return -ENODATA;

	ret = s2mu005_fg_get_capacity(priv, &capacity);
	if (ret)
		return ret;
	if (capacity >= 100) {
		*value = 0;
		return 0;
	}

	ret = s2mu005_fg_get_current_avg(priv, &current_avg);
	if (ret)
		return ret;
	if (current_avg <= 0)
		return -ENODATA;

	remaining_uah = (s64)priv->charge_full_uah * (100 - capacity) / 100;
	*value = div_s64(remaining_uah * 3600, current_avg);

	return 0;
}

static int s2mu005_fg_get_health(struct s2mu005_fg *priv, int *value)
{
	union power_supply_propval prop;
	int ret;

	ret = power_supply_get_property_from_supplier(priv->psy,
						      POWER_SUPPLY_PROP_HEALTH,
						      &prop);
	*value = ret ? POWER_SUPPLY_HEALTH_GOOD : prop.intval;

	return 0;
}

static int s2mu005_fg_get_present(struct s2mu005_fg *priv, int *value)
{
	union power_supply_propval prop;
	int ret;

	ret = power_supply_get_property_from_supplier(priv->psy,
						      POWER_SUPPLY_PROP_PRESENT,
						      &prop);
	*value = ret ? 1 : prop.intval;

	return 0;
}

static const enum power_supply_property s2mu005_fg_properties[] = {
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_AVG,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CURRENT_AVG,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_TEMP_AMBIENT,
	POWER_SUPPLY_PROP_CHARGE_CONTROL_START_THRESHOLD,
	POWER_SUPPLY_PROP_CHARGE_CONTROL_END_THRESHOLD,
	POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_CHARGE_COUNTER,
	POWER_SUPPLY_PROP_ENERGY_FULL,
	POWER_SUPPLY_PROP_ENERGY_FULL_DESIGN,
	POWER_SUPPLY_PROP_ENERGY_NOW,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_TIME_TO_FULL_NOW,
};

static int s2mu005_fg_get_property(struct power_supply *psy,
				   enum power_supply_property psp,
				   union power_supply_propval *val)
{
	struct s2mu005_fg *priv = power_supply_get_drvdata(psy);

	switch (psp) {
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		return s2mu005_fg_get_voltage_now(priv, &val->intval);
	case POWER_SUPPLY_PROP_VOLTAGE_AVG:
		return s2mu005_fg_get_voltage_avg(priv, &val->intval);
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		return s2mu005_fg_get_current_now(priv, &val->intval);
	case POWER_SUPPLY_PROP_CURRENT_AVG:
		return s2mu005_fg_get_current_avg(priv, &val->intval);
	case POWER_SUPPLY_PROP_CAPACITY:
		return s2mu005_fg_get_capacity(priv, &val->intval);
	case POWER_SUPPLY_PROP_STATUS:
		return s2mu005_fg_get_status(priv, &val->intval);
	case POWER_SUPPLY_PROP_TEMP:
		return s2mu005_fg_get_temp(priv, &val->intval);
	case POWER_SUPPLY_PROP_TEMP_AMBIENT:
		return s2mu005_fg_get_temp_ambient(priv, &val->intval);
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_START_THRESHOLD:
		val->intval = READ_ONCE(priv->start_threshold);
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_END_THRESHOLD:
		val->intval = READ_ONCE(priv->end_threshold);
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_FULL:
		val->intval = priv->charge_full_uah;
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
		val->intval = priv->charge_full_design_uah;
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_COUNTER:
		return s2mu005_fg_get_charge_counter(priv, &val->intval);
	case POWER_SUPPLY_PROP_ENERGY_FULL:
		val->intval = priv->energy_full_uwh;
		return 0;
	case POWER_SUPPLY_PROP_ENERGY_FULL_DESIGN:
		val->intval = priv->energy_full_design_uwh;
		return 0;
	case POWER_SUPPLY_PROP_ENERGY_NOW:
		return s2mu005_fg_get_energy_now(priv, &val->intval);
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = priv->technology;
		return 0;
	case POWER_SUPPLY_PROP_HEALTH:
		return s2mu005_fg_get_health(priv, &val->intval);
	case POWER_SUPPLY_PROP_PRESENT:
		return s2mu005_fg_get_present(priv, &val->intval);
	case POWER_SUPPLY_PROP_TIME_TO_FULL_NOW:
		return s2mu005_fg_get_time_to_full(priv, &val->intval);
	default:
		return -EINVAL;
	}
}

/*
 * The thresholds are kept here, on the battery, where UPower looks for
 * them; the charger that supplies this battery reads them and switches
 * charging. Each one is set on its own, the charger copes with any pair.
 */
static int s2mu005_fg_set_property(struct power_supply *psy,
				   enum power_supply_property psp,
				   const union power_supply_propval *val)
{
	struct s2mu005_fg *priv = power_supply_get_drvdata(psy);

	switch (psp) {
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_START_THRESHOLD:
		if (val->intval < 0 || val->intval > 100)
			return -EINVAL;
		WRITE_ONCE(priv->start_threshold, val->intval);
		break;
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_END_THRESHOLD:
		if (val->intval < 0 || val->intval > 100)
			return -EINVAL;
		WRITE_ONCE(priv->end_threshold, val->intval);
		break;
	default:
		return -EINVAL;
	}

	power_supply_changed(psy);

	return 0;
}

static int s2mu005_fg_property_is_writeable(struct power_supply *psy,
					    enum power_supply_property psp)
{
	return psp == POWER_SUPPLY_PROP_CHARGE_CONTROL_START_THRESHOLD ||
	       psp == POWER_SUPPLY_PROP_CHARGE_CONTROL_END_THRESHOLD;
}

static void s2mu005_fg_external_power_changed(struct power_supply *psy)
{
	power_supply_changed(psy);
}

static const struct power_supply_desc s2mu005_fg_desc = {
	.name = "s2mu005-fuel-gauge",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = s2mu005_fg_properties,
	.num_properties = ARRAY_SIZE(s2mu005_fg_properties),
	.get_property = s2mu005_fg_get_property,
	.set_property = s2mu005_fg_set_property,
	.property_is_writeable = s2mu005_fg_property_is_writeable,
	.external_power_changed = s2mu005_fg_external_power_changed,
};

/*
 * The S2MU106 fuel gauge shares the direct STATUS/RVBAT/RCURCC/RSOC
 * registers and their scaling, but not the MONOUT average-monitoring path,
 * so the averaged voltage and current are not exposed on it.
 */
static const enum power_supply_property s2mu106_fg_properties[] = {
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_STATUS,
};

static const struct power_supply_desc s2mu106_fg_desc = {
	.name = "s2mu106-fuel-gauge",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = s2mu106_fg_properties,
	.num_properties = ARRAY_SIZE(s2mu106_fg_properties),
	.get_property = s2mu005_fg_get_property,
};

struct s2mu005_fg_variant {
	const struct power_supply_desc *desc;
	bool has_monout;
};

static const struct s2mu005_fg_variant s2mu005_fg_variant = {
	.desc = &s2mu005_fg_desc,
	.has_monout = true,
};

static const struct power_supply_desc s2mu004_fg_desc = {
	.name = "s2mu004-fuel-gauge",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = s2mu005_fg_properties,
	.num_properties = ARRAY_SIZE(s2mu005_fg_properties),
	.get_property = s2mu005_fg_get_property,
	.set_property = s2mu005_fg_set_property,
	.property_is_writeable = s2mu005_fg_property_is_writeable,
	.external_power_changed = s2mu005_fg_external_power_changed,
};

static const struct s2mu005_fg_variant s2mu004_fg_variant = {
	.desc = &s2mu004_fg_desc,
	.has_monout = true,
};

static const struct s2mu005_fg_variant s2mu106_fg_variant = {
	.desc = &s2mu106_fg_desc,
	.has_monout = false,
};

static int s2mu005_fg_i2c_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct s2mu005_fg *priv;
	struct power_supply_config psy_cfg = {};
	struct power_supply_battery_info *binfo;
	const struct s2mu005_fg_variant *variant;
	struct device_node *zone;
	int ret;

	priv = devm_kzalloc_obj(dev, *priv);
	if (!priv)
		return -ENOMEM;

	dev_set_drvdata(dev, priv);
	priv->dev = dev;

	priv->regmap = devm_regmap_init_i2c(client, &s2mu005_fg_regmap_config);
	if (IS_ERR(priv->regmap))
		return dev_err_probe(dev, PTR_ERR(priv->regmap),
				     "failed to initialize regmap\n");

	ret = devm_mutex_init(dev, &priv->monout_mutex);
	if (ret)
		return dev_err_probe(dev, ret, "failed to initialize MONOUT mutex\n");

	variant = device_get_match_data(dev);
	priv->has_monout = variant->has_monout;

	/* the battery thermistor's thermal zone, by its name (the node name) */
	zone = of_parse_phandle(dev->of_node, "samsung,battery-thermal-zone", 0);
	if (zone) {
		priv->temp_zone = devm_kstrdup(dev, zone->name, GFP_KERNEL);
		of_node_put(zone);
		if (!priv->temp_zone)
			return -ENOMEM;
	}

	priv->start_threshold = 0;
	priv->end_threshold = 100;
	priv->charge_full_uah = 3500000;
	priv->charge_full_design_uah = 3500000;
	priv->energy_full_uwh = 15225000;
	priv->energy_full_design_uwh = 15225000;
	priv->technology = POWER_SUPPLY_TECHNOLOGY_LION;

	psy_cfg.drv_data = priv;
	psy_cfg.fwnode = dev_fwnode(dev);
	priv->psy = devm_power_supply_register(priv->dev, variant->desc, &psy_cfg);
	if (IS_ERR(priv->psy))
		return dev_err_probe(dev, PTR_ERR(priv->psy),
				     "failed to register power supply subsystem\n");

	if (!power_supply_get_battery_info(priv->psy, &binfo)) {
		if (binfo->charge_full_design_uah > 0) {
			priv->charge_full_design_uah = binfo->charge_full_design_uah;
			priv->charge_full_uah = binfo->charge_full_design_uah;
		}
		if (binfo->energy_full_design_uwh > 0) {
			priv->energy_full_design_uwh = binfo->energy_full_design_uwh;
			priv->energy_full_uwh = binfo->energy_full_design_uwh;
		}
		if (binfo->technology != POWER_SUPPLY_TECHNOLOGY_UNKNOWN)
			priv->technology = binfo->technology;
		power_supply_put_battery_info(priv->psy, binfo);
	} else {
		dev_warn(dev, "no monitored-battery, using default battery data\n");
	}

	if (client->irq > 0) {
		ret = devm_request_threaded_irq(priv->dev, client->irq, NULL,
						s2mu005_handle_irq, IRQF_ONESHOT,
						variant->desc->name, priv);
		if (ret)
			return dev_err_probe(dev, ret, "failed to request IRQ\n");
	}

	return 0;
}

static const struct of_device_id s2mu005_fg_of_match_table[] = {
	{
		.compatible = "samsung,s2mu005-fuel-gauge",
		.data = &s2mu005_fg_variant,
	},
	{
		.compatible = "samsung,s2mu004-fuel-gauge",
		.data = &s2mu004_fg_variant,
	},
	{
		.compatible = "samsung,s2mu106-fuel-gauge",
		.data = &s2mu106_fg_variant,
	},
	{ }
};
MODULE_DEVICE_TABLE(of, s2mu005_fg_of_match_table);

static struct i2c_driver s2mu005_fg_i2c_driver = {
	.probe = s2mu005_fg_i2c_probe,
	.driver = {
		.name = "s2mu005-fuel-gauge",
		.of_match_table = s2mu005_fg_of_match_table,
	},
};
module_i2c_driver(s2mu005_fg_i2c_driver);

MODULE_DESCRIPTION("Samsung S2MU005 PMIC Battery Fuel Gauge Driver");
MODULE_AUTHOR("Yassine Oudjana <y.oudjana@protonmail.com>");
MODULE_AUTHOR("Kaustabh Chakraborty <kauschluss@disroot.org>");
MODULE_LICENSE("GPL");
