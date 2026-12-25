// SPDX-License-Identifier: GPL-2.0
/*
 * Charger driver for the Samsung S2MU004 IF PMIC.
 *
 * Reads the MUIC BC1.2 result, sets safe charge parameters and implements the
 * charging policy: battery temperature zones, charge-control thresholds from
 * the monitored battery and charger status/health/fault reporting.
 */

#include <linux/bitfield.h>
#include <linux/devm-helpers.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/workqueue.h>

#include <linux/mfd/samsung/core.h>
#include <linux/mfd/samsung/s2mu004.h>

#define S2MU004_POLL_MS			2000
#define S2MU004_BATTERY_NAME		"s2mu004-fuel-gauge"
#define S2MU004_FLOAT_MV_DEFAULT	4350
#define S2MU004_FLOAT_MV_REDUCED	4150
#define S2MU004_WARM_CURRENT_MA		1250
#define S2MU004_COOL_CURRENT_MA		850
#define S2MU004_TOPOFF1_MA		350
#define S2MU004_TOPOFF2_MA		175

/* Below this temperature charging stops until it rises again (vendor 2nd block) */
#define S2MU004_TEMP_COLD_BLOCK		50	/* 5.0 degC */
#define S2MU004_TEMP_COLD_RECOVER	100	/* 10.0 degC */

enum s2mu004_zone {
	S2MU004_ZONE_NORMAL,
	S2MU004_ZONE_COOL,
	S2MU004_ZONE_WARM,
	S2MU004_ZONE_COLD,
	S2MU004_ZONE_HOT,
};

struct s2mu004_chgr {
	struct device *dev;
	struct regmap *regmap;
	struct power_supply *psy;
	struct delayed_work work;
	struct mutex lock;

	int vbus;
	int usb_type;
	int status;
	int health;
	int input_ma;
	int charge_ma;
	int float_mv;
	bool present;
	bool mode_charging;
	unsigned long last_rescan;
	unsigned int rescan_count;

	/* battery data from the monitored simple-battery node */
	int float_mv_default;
	int float_mv_reduced;
	int warm_ma;
	int cool_ma;
	int topoff1_ma;
	int topoff2_ma;
	bool temp_limits;
	int temp_min;		/* tenths of degC */
	int temp_max;
	int temp_alert_min;
	int temp_alert_max;
	enum s2mu004_zone zone;
	bool threshold_hold;
};

static const char * const s2mu004_chgr_supplicants[] = {
	S2MU004_BATTERY_NAME,
};

static int s2mu004_set_input(struct s2mu004_chgr *priv, int ma)
{
	unsigned int val;

	if (ma <= 100)
		val = 0x02;
	else if (ma <= 2500)
		val = (ma - 50) / 25;
	else
		val = 0x62;

	priv->input_ma = ma;
	return regmap_update_bits(priv->regmap, S2MU004_REG_SC_CTRL2,
				  S2MU004_INPUT_CURRENT_MASK, val);
}

static int s2mu004_set_charge(struct s2mu004_chgr *priv, int ma)
{
	unsigned int val;

	if (ma <= 100)
		val = 0x03;
	else if (ma <= 3150)
		val = (ma / 25) - 1;
	else
		val = 0x7d;

	priv->charge_ma = ma;
	return regmap_update_bits(priv->regmap, S2MU004_REG_SC_CTRL9,
				  S2MU004_FAST_CHG_CURR_MASK, val);
}

static int s2mu004_set_float(struct s2mu004_chgr *priv, int mv)
{
	unsigned int val;

	val = clamp((mv - 3900) / 10, 0, 63);
	priv->float_mv = mv;

	return regmap_update_bits(priv->regmap, S2MU004_REG_SC_CTRL6,
				  S2MU004_VF_VBAT_MASK, val);
}

static int s2mu004_set_charging(struct s2mu004_chgr *priv, bool enable)
{
	unsigned int mode = enable ? S2MU004_CTRL0_MODE_CHG :
				     S2MU004_CTRL0_MODE_BUCK;
	int ret;

	ret = regmap_update_bits(priv->regmap, S2MU004_REG_SC_CTRL0,
				 S2MU004_CTRL0_REG_MODE_MASK, mode);
	if (!ret && enable)
		ret = regmap_update_bits(priv->regmap, S2MU004_REG_SC_CTRL0,
					 S2MU004_CTRL0_EN_CHG,
					 S2MU004_CTRL0_EN_CHG);
	if (!ret)
		priv->mode_charging = enable;
	else
		dev_err(priv->dev, "failed to %s charging (%d)\n",
			enable ? "enable" : "disable", ret);

	return ret;
}

static void s2mu004_read_muic(struct s2mu004_chgr *priv,
			      unsigned int *dev1, unsigned int *dev2,
			      unsigned int *adc, unsigned int *chg_type,
			      unsigned int *apple)
{
	regmap_read(priv->regmap, S2MU004_REG_MUIC_DEV1, dev1);
	regmap_read(priv->regmap, S2MU004_REG_MUIC_DEV2, dev2);
	regmap_read(priv->regmap, S2MU004_REG_MUIC_ADC, adc);
	regmap_read(priv->regmap, S2MU004_REG_MUIC_CHG_TYPE, chg_type);
	regmap_read(priv->regmap, S2MU004_REG_MUIC_APPLE, apple);
}

static int s2mu004_detect_usb_type(unsigned int dev1, unsigned int dev2,
				   unsigned int chg_type, unsigned int apple)
{
	if (dev1 & (S2MU004_MUIC_DEV1_DCP | S2MU004_MUIC_DEV1_T1_T2) ||
	    (chg_type & (S2MU004_MUIC_CHG_DCP | S2MU004_MUIC_CHG_TA_MASK)) ||
	    (apple & S2MU004_MUIC_APPLE_CHG_MASK))
		return POWER_SUPPLY_USB_TYPE_DCP;

	if (dev1 & S2MU004_MUIC_DEV1_CDP)
		return POWER_SUPPLY_USB_TYPE_CDP;

	if (dev1 & S2MU004_MUIC_DEV1_SDP ||
	    dev2 & S2MU004_MUIC_DEV2_SDP_1P8S ||
	    apple & S2MU004_MUIC_APPLE_SDP_DCD)
		return POWER_SUPPLY_USB_TYPE_SDP;

	return POWER_SUPPLY_USB_TYPE_UNKNOWN;
}

static void s2mu004_muic_rescan(struct s2mu004_chgr *priv)
{
	/*
	 * The bootloader leaves the MUIC in its power-on state and the
	 * secondary BC1.2 D+/D- detection is only started by writing
	 * MUIC_BCD_RESCAN.  Disable the RID/ADC path first so D+/D- are
	 * available for charger type detection, as the downstream driver
	 * does in its SECOND_ATTACH state.
	 */
	regmap_update_bits(priv->regmap, S2MU004_REG_MUIC_RID_CTRL,
			   S2MU004_MUIC_RID_ADC_OFF,
			   S2MU004_MUIC_RID_ADC_OFF);
	msleep(100);
	regmap_update_bits(priv->regmap, S2MU004_REG_MUIC_BCD_RESCAN,
			   S2MU004_MUIC_BCD_RESCAN_BIT,
			   S2MU004_MUIC_BCD_RESCAN_BIT);
	msleep(200);
}

static void s2mu004_read_battery(struct s2mu004_chgr *priv,
				 int *temp, bool *temp_valid,
				 int *capacity, bool *capacity_valid,
				 int *start, int *end)
{
	struct power_supply *bat;
	union power_supply_propval prop;

	*temp_valid = false;
	*capacity_valid = false;
	*start = 0;
	*end = 100;

	bat = power_supply_get_by_name(S2MU004_BATTERY_NAME);
	if (!bat)
		return;

	if (!power_supply_get_property(bat, POWER_SUPPLY_PROP_TEMP, &prop)) {
		*temp = prop.intval;
		*temp_valid = true;
	} else if (!power_supply_get_property(bat,
					      POWER_SUPPLY_PROP_TEMP_AMBIENT,
					      &prop)) {
		*temp = prop.intval;
		*temp_valid = true;
	}

	if (!power_supply_get_property(bat, POWER_SUPPLY_PROP_CAPACITY, &prop)) {
		*capacity = prop.intval;
		*capacity_valid = true;
	}
	if (!power_supply_get_property(bat,
				       POWER_SUPPLY_PROP_CHARGE_CONTROL_START_THRESHOLD,
				       &prop))
		*start = prop.intval;
	if (!power_supply_get_property(bat,
				       POWER_SUPPLY_PROP_CHARGE_CONTROL_END_THRESHOLD,
				       &prop))
		*end = prop.intval;

	power_supply_put(bat);
}

static enum s2mu004_zone s2mu004_update_zone(struct s2mu004_chgr *priv,
					     bool temp_valid, int temp)
{
	enum s2mu004_zone zone = priv->zone;
	int cold_recover, hot_recover;

	if (!priv->temp_limits || !temp_valid)
		return S2MU004_ZONE_NORMAL;

	cold_recover = max(priv->temp_min + 50, S2MU004_TEMP_COLD_RECOVER);
	hot_recover = priv->temp_max - 50;

	switch (zone) {
	case S2MU004_ZONE_COLD:
		if (temp < cold_recover)
			break;
		if (temp < priv->temp_alert_min)
			zone = S2MU004_ZONE_COOL;
		else if (temp > priv->temp_alert_max)
			zone = S2MU004_ZONE_WARM;
		else
			zone = S2MU004_ZONE_NORMAL;
		break;
	case S2MU004_ZONE_HOT:
		if (temp > hot_recover)
			break;
		if (temp > priv->temp_alert_max)
			zone = S2MU004_ZONE_WARM;
		else if (temp < priv->temp_alert_min)
			zone = S2MU004_ZONE_COOL;
		else
			zone = S2MU004_ZONE_NORMAL;
		break;
	case S2MU004_ZONE_COOL:
		if (temp <= priv->temp_min || temp < S2MU004_TEMP_COLD_BLOCK)
			zone = S2MU004_ZONE_COLD;
		else if (temp >= priv->temp_alert_min + 50)
			zone = S2MU004_ZONE_NORMAL;
		break;
	case S2MU004_ZONE_WARM:
		if (temp >= priv->temp_max)
			zone = S2MU004_ZONE_HOT;
		else if (temp <= priv->temp_alert_max - 20)
			zone = S2MU004_ZONE_NORMAL;
		break;
	case S2MU004_ZONE_NORMAL:
	default:
		if (temp <= priv->temp_min || temp < S2MU004_TEMP_COLD_BLOCK)
			zone = S2MU004_ZONE_COLD;
		else if (temp >= priv->temp_max)
			zone = S2MU004_ZONE_HOT;
		else if (temp < priv->temp_alert_min)
			zone = S2MU004_ZONE_COOL;
		else if (temp > priv->temp_alert_max)
			zone = S2MU004_ZONE_WARM;
		else
			zone = S2MU004_ZONE_NORMAL;
		break;
	}

	return zone;
}

static bool s2mu004_zone_blocked(enum s2mu004_zone zone)
{
	return zone == S2MU004_ZONE_COLD || zone == S2MU004_ZONE_HOT;
}

static int s2mu004_temp_health(enum s2mu004_zone zone)
{
	switch (zone) {
	case S2MU004_ZONE_COLD:
		return POWER_SUPPLY_HEALTH_COLD;
	case S2MU004_ZONE_HOT:
		return POWER_SUPPLY_HEALTH_OVERHEAT;
	case S2MU004_ZONE_COOL:
		return POWER_SUPPLY_HEALTH_COOL;
	case S2MU004_ZONE_WARM:
		return POWER_SUPPLY_HEALTH_WARM;
	default:
		return POWER_SUPPLY_HEALTH_GOOD;
	}
}

static void s2mu004_poll_work(struct work_struct *work)
{
	struct s2mu004_chgr *priv = container_of(to_delayed_work(work),
						 struct s2mu004_chgr, work);
	unsigned int sts0, sts1, sts3, dev1, dev2, adc, chg_type, apple;
	int vbus, usb_type, status, health, in_ma, base_in, base_chg, chg_ma;
	int float_mv, temp = 0, capacity = 0, start = 0, end = 100;
	bool temp_valid, capacity_valid, present, allowed;
	enum s2mu004_zone zone;
	int old_vbus, old_usb, old_status, old_health, old_in, old_chg;
	int old_float;
	bool old_present;

	if (!regmap_read(priv->regmap, S2MU004_REG_SC_STATUS0, &sts0) &&
	    !regmap_read(priv->regmap, S2MU004_REG_SC_STATUS1, &sts1) &&
	    !regmap_read(priv->regmap, S2MU004_REG_SC_STATUS3, &sts3)) {
		unsigned int chgin = FIELD_GET(S2MU004_CHGIN_STATUS_MASK, sts0);
		unsigned int fault = FIELD_GET(S2MU004_FAULT_STATUS_MASK, sts1);

		old_vbus = priv->vbus;
		old_usb = priv->usb_type;
		old_status = priv->status;
		old_health = priv->health;
		old_in = priv->input_ma;
		old_chg = priv->charge_ma;
		old_float = priv->float_mv;
		old_present = priv->present;

		s2mu004_read_muic(priv, &dev1, &dev2, &adc, &chg_type, &apple);

		vbus = (chgin == S2MU004_CHGIN_STATUS_GOOD ||
			chgin == S2MU004_CHGIN_STATUS_GOOD_B) ||
		       (apple & S2MU004_MUIC_APPLE_VBUS) ||
		       (dev1 & (S2MU004_MUIC_DEV1_DCP | S2MU004_MUIC_DEV1_CDP |
				S2MU004_MUIC_DEV1_T1_T2 | S2MU004_MUIC_DEV1_SDP |
				S2MU004_MUIC_DEV1_UART));

		/* Start BC1.2 detection on attach and retry while unknown. */
		if (vbus && (!priv->vbus ||
			     (priv->usb_type == POWER_SUPPLY_USB_TYPE_UNKNOWN &&
			      time_after(jiffies, priv->last_rescan +
					 msecs_to_jiffies(5000))))) {
			unsigned int ctrl1, sw_ctrl, rid_ctrl;

			s2mu004_muic_rescan(priv);
			priv->last_rescan = jiffies;
			priv->rescan_count++;
			s2mu004_read_muic(priv, &dev1, &dev2, &adc,
					  &chg_type, &apple);
			regmap_read(priv->regmap, S2MU004_REG_MUIC_CTRL1,
				    &ctrl1);
			regmap_read(priv->regmap, S2MU004_REG_MUIC_SW_CTRL,
				    &sw_ctrl);
			regmap_read(priv->regmap, S2MU004_REG_MUIC_RID_CTRL,
				    &rid_ctrl);
			dev_info(priv->dev,
				 "muic rescan #%u: dev1=0x%02x dev2=0x%02x adc=0x%02x chg_type=0x%02x apple=0x%02x ctrl1=0x%02x sw=0x%02x rid=0x%02x\n",
				 priv->rescan_count, dev1, dev2, adc, chg_type,
				 apple, ctrl1, sw_ctrl, rid_ctrl);
		} else if (!vbus && priv->vbus) {
			/* Re-enable RID/ADC detection once VBUS is gone. */
			regmap_update_bits(priv->regmap,
					   S2MU004_REG_MUIC_RID_CTRL,
					   S2MU004_MUIC_RID_ADC_OFF, 0);
			priv->last_rescan = 0;
		}

		present = !!(sts3 & S2MU004_STATUS3_BAT_DET);
		s2mu004_read_battery(priv, &temp, &temp_valid,
				     &capacity, &capacity_valid, &start, &end);

		if (!vbus) {
			usb_type = POWER_SUPPLY_USB_TYPE_UNKNOWN;
			base_in = 500;
			base_chg = 500;
			priv->zone = S2MU004_ZONE_NORMAL;
			priv->threshold_hold = false;
			zone = S2MU004_ZONE_NORMAL;
			float_mv = priv->float_mv_default;
			status = POWER_SUPPLY_STATUS_DISCHARGING;
			health = POWER_SUPPLY_HEALTH_GOOD;
			allowed = false;
		} else {
			usb_type = s2mu004_detect_usb_type(dev1, dev2,
							   chg_type, apple);
			switch (usb_type) {
			case POWER_SUPPLY_USB_TYPE_DCP:
				base_in = 1500;
				base_chg = 1800;
				break;
			case POWER_SUPPLY_USB_TYPE_CDP:
				base_in = 1500;
				base_chg = 1500;
				break;
			default:
				base_in = 500;
				base_chg = 500;
				break;
			}

			zone = s2mu004_update_zone(priv, temp_valid, temp);
			priv->zone = zone;

			/* charge_control_end_threshold / start_threshold */
			if (end > 0 && end < 100) {
				int start_level = start;

				if (start_level <= 0 || start_level >= end)
					start_level = max(0, end - 2);
				if (priv->threshold_hold) {
					if (capacity_valid && capacity < start_level)
						priv->threshold_hold = false;
				} else if (capacity_valid && capacity >= end) {
					priv->threshold_hold = true;
				}
			} else {
				priv->threshold_hold = false;
			}

			allowed = !s2mu004_zone_blocked(zone) &&
				  !priv->threshold_hold && present;

			if (zone == S2MU004_ZONE_COOL || zone == S2MU004_ZONE_COLD)
				chg_ma = min(base_chg, priv->cool_ma);
			else if (zone == S2MU004_ZONE_WARM || zone == S2MU004_ZONE_HOT)
				chg_ma = min(base_chg, priv->warm_ma);
			else
				chg_ma = base_chg;
			in_ma = base_in;
			float_mv = (zone == S2MU004_ZONE_NORMAL) ?
				   priv->float_mv_default :
				   priv->float_mv_reduced;

			health = s2mu004_temp_health(zone);
			if (!present)
				health = POWER_SUPPLY_HEALTH_NO_BATTERY;
			if (chgin == S2MU004_CHGIN_STATUS_OVP)
				health = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
			else if (fault == S2MU004_FAULT_TSD)
				health = POWER_SUPPLY_HEALTH_OVERHEAT;
			else if (fault == S2MU004_FAULT_WD_SUSPEND ||
				 fault == S2MU004_FAULT_WD_RESET)
				health = POWER_SUPPLY_HEALTH_WATCHDOG_TIMER_EXPIRE;

			if (priv->threshold_hold) {
				status = POWER_SUPPLY_STATUS_FULL;
			} else if (s2mu004_zone_blocked(zone)) {
				status = POWER_SUPPLY_STATUS_NOT_CHARGING;
			} else if (sts1 & S2MU004_STATUS1_SELF_DISCHG) {
				status = POWER_SUPPLY_STATUS_DISCHARGING;
			} else if (sts1 & (S2MU004_STATUS1_DONE |
					   S2MU004_STATUS1_TOPOFF)) {
				status = POWER_SUPPLY_STATUS_FULL;
			} else if (!allowed) {
				status = POWER_SUPPLY_STATUS_NOT_CHARGING;
			} else if (chgin == S2MU004_CHGIN_STATUS_GOOD ||
				   chgin == S2MU004_CHGIN_STATUS_GOOD_B) {
				status = POWER_SUPPLY_STATUS_CHARGING;
			} else {
				status = POWER_SUPPLY_STATUS_NOT_CHARGING;
			}
		}

		if (!vbus) {
			chg_ma = base_chg;
			in_ma = base_in;
		}

		if (!vbus || in_ma != priv->input_ma)
			s2mu004_set_input(priv, in_ma);
		if (!vbus || chg_ma != priv->charge_ma)
			s2mu004_set_charge(priv, chg_ma);
		if (!vbus || float_mv != priv->float_mv)
			s2mu004_set_float(priv, float_mv);

		/*
		 * The policy decides the charger mode: charge or buck-only.
		 * Re-assert BUCK on every poll while charging is disallowed:
		 * the PMIC can enter CHG mode on VBUS attach even when the
		 * driver previously selected BUCK, and the cached
		 * mode_charging flag would otherwise hide that.
		 */
		if (allowed != priv->mode_charging || (vbus && !allowed))
			s2mu004_set_charging(priv, allowed);

		priv->vbus = vbus;
		priv->usb_type = usb_type;
		priv->status = status;
		priv->health = health;
		priv->present = present;

		if (vbus != old_vbus || usb_type != old_usb ||
		    status != old_status || health != old_health ||
		    in_ma != old_in || chg_ma != old_chg ||
		    float_mv != old_float || present != old_present) {
			dev_info(priv->dev,
				 "cable change: vbus=%d usb=%d status=%d health=%d in=%d chg=%d float=%d sts0=0x%02x sts1=0x%02x sts3=0x%02x dev1=0x%02x dev2=0x%02x adc=0x%02x chg_type=0x%02x apple=0x%02x\n",
				 vbus, usb_type, status, health, in_ma,
				 chg_ma, float_mv, sts0, sts1, sts3, dev1,
				 dev2, adc, chg_type, apple);
			power_supply_changed(priv->psy);
		}
	}

	schedule_delayed_work(&priv->work, msecs_to_jiffies(S2MU004_POLL_MS));
}

static int s2mu004_chgr_get_property(struct power_supply *psy,
				     enum power_supply_property psp,
				     union power_supply_propval *val)
{
	struct s2mu004_chgr *priv = power_supply_get_drvdata(psy);

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = priv->vbus;
		break;
	case POWER_SUPPLY_PROP_USB_TYPE:
		val->intval = priv->usb_type;
		break;
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = priv->status;
		break;
	case POWER_SUPPLY_PROP_HEALTH:
		val->intval = priv->health;
		break;
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = priv->present;
		break;
	case POWER_SUPPLY_PROP_CHARGE_TYPE:
		if (priv->status != POWER_SUPPLY_STATUS_CHARGING) {
			val->intval = POWER_SUPPLY_CHARGE_TYPE_NONE;
		} else if (priv->usb_type == POWER_SUPPLY_USB_TYPE_SDP ||
			   priv->usb_type == POWER_SUPPLY_USB_TYPE_CDP) {
			val->intval = POWER_SUPPLY_CHARGE_TYPE_STANDARD;
		} else {
			val->intval = POWER_SUPPLY_CHARGE_TYPE_FAST;
		}
		break;
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		val->intval = priv->input_ma * 1000;
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT:
		val->intval = priv->charge_ma * 1000;
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE:
		val->intval = priv->float_mv * 1000;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static const enum power_supply_property s2mu004_chgr_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_USB_TYPE,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_CHARGE_TYPE,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE,
};

static const struct power_supply_desc s2mu004_chgr_desc = {
	.name = "s2mu004-charger",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = s2mu004_chgr_props,
	.num_properties = ARRAY_SIZE(s2mu004_chgr_props),
	.get_property = s2mu004_chgr_get_property,
	.usb_types = BIT(POWER_SUPPLY_USB_TYPE_SDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_DCP) |
		     BIT(POWER_SUPPLY_USB_TYPE_CDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_UNKNOWN),
};

static void s2mu004_parse_battery_info(struct s2mu004_chgr *priv)
{
	struct power_supply_battery_info *info;
	int uv;

	priv->float_mv_default = S2MU004_FLOAT_MV_DEFAULT;
	priv->float_mv_reduced = S2MU004_FLOAT_MV_REDUCED;
	priv->warm_ma = S2MU004_WARM_CURRENT_MA;
	priv->cool_ma = S2MU004_COOL_CURRENT_MA;
	priv->topoff1_ma = S2MU004_TOPOFF1_MA;
	priv->topoff2_ma = S2MU004_TOPOFF2_MA;
	priv->temp_limits = false;

	if (power_supply_get_battery_info(priv->psy, &info)) {
		dev_warn(priv->dev,
			 "no monitored-battery, using 4.35 V and no temperature limits\n");
		return;
	}

	uv = info->constant_charge_voltage_max_uv > 0 ?
	     info->constant_charge_voltage_max_uv : info->voltage_max_design_uv;
	if (uv >= 3900000 && uv <= 4530000)
		priv->float_mv_default = uv / 1000;

	if (info->charge_term_current_ua >= 100000 &&
	    info->charge_term_current_ua <= 475000) {
		priv->topoff1_ma = info->charge_term_current_ua / 1000;
		priv->topoff2_ma = max(100, priv->topoff1_ma / 2);
	}

	if (info->temp_min != INT_MIN && info->temp_max != INT_MAX) {
		priv->temp_limits = true;
		priv->temp_min = info->temp_min * 10;
		priv->temp_max = info->temp_max * 10;
		priv->temp_alert_min = info->temp_alert_min != INT_MIN ?
				       info->temp_alert_min * 10 : priv->temp_min;
		priv->temp_alert_max = info->temp_alert_max != INT_MAX ?
				       info->temp_alert_max * 10 : priv->temp_max;
	}

	power_supply_put_battery_info(priv->psy, info);

	dev_info(priv->dev,
		 "float %d mV, top-off %d/%d mA, temperature limits %s\n",
		 priv->float_mv_default, priv->topoff1_ma, priv->topoff2_ma,
		 priv->temp_limits ? "on" : "off");
}

static int s2mu004_chgr_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct sec_pmic_dev *pmic = dev_get_drvdata(dev->parent);
	struct power_supply_config cfg = {};
	struct s2mu004_chgr *priv;
	unsigned int rev, ctrl0;
	int ret;

	if (!pmic || !pmic->regmap_pmic)
		return dev_err_probe(dev, -ENODEV, "no parent PMIC regmap\n");

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = dev;
	priv->regmap = pmic->regmap_pmic;
	priv->usb_type = POWER_SUPPLY_USB_TYPE_UNKNOWN;
	priv->status = POWER_SUPPLY_STATUS_UNKNOWN;
	priv->health = POWER_SUPPLY_HEALTH_GOOD;
	priv->float_mv = -1;
	priv->input_ma = -1;
	priv->charge_ma = -1;
	platform_set_drvdata(pdev, priv);

	ret = devm_mutex_init(dev, &priv->lock);
	if (ret)
		return ret;

	regmap_read(priv->regmap, S2MU004_REG_REV_ID, &rev);
	regmap_read(priv->regmap, S2MU004_REG_SC_CTRL0, &ctrl0);
	priv->mode_charging = FIELD_GET(S2MU004_CTRL0_REG_MODE_MASK, ctrl0) ==
			      S2MU004_CTRL0_MODE_CHG;
	dev_info(dev, "S2MU004 rev 0x%02x ctrl0 0x%02x\n", rev, ctrl0);

	/* watchdog off, IVR recovery on */
	regmap_update_bits(priv->regmap, S2MU004_REG_SC_CTRL13,
			   S2MU004_CTRL13_WDT_EN | S2MU004_CTRL13_IVR_RECOVERY,
			   S2MU004_CTRL13_IVR_RECOVERY);

	/* top-off timer 90 min, WDT time don't care */
	regmap_update_bits(priv->regmap, S2MU004_REG_SC_CTRL17,
			   S2MU004_TOPOFF_TIME_MASK, 6 << 3);
	/* cool charging current 450 mA */
	regmap_update_bits(priv->regmap, S2MU004_REG_SC_CTRL8,
			   S2MU004_COOL_CHG_CURR_MASK, 0x11);
	/* initial safe currents: USB default 500 mA */
	s2mu004_set_input(priv, 500);
	s2mu004_set_charge(priv, 500);
	/* make sure the charger switch is enabled; keep the bootloader mode */
	regmap_update_bits(priv->regmap, S2MU004_REG_SC_CTRL0,
			   S2MU004_CTRL0_EN_CHG, S2MU004_CTRL0_EN_CHG);

	cfg.drv_data = priv;
	cfg.fwnode = dev_fwnode(dev->parent);
	cfg.supplied_to = (char **)s2mu004_chgr_supplicants;
	cfg.num_supplicants = ARRAY_SIZE(s2mu004_chgr_supplicants);
	priv->psy = devm_power_supply_register(dev, &s2mu004_chgr_desc, &cfg);
	if (IS_ERR(priv->psy))
		return dev_err_probe(dev, PTR_ERR(priv->psy),
				     "failed to register power supply\n");

	s2mu004_parse_battery_info(priv);

	/* float voltage from the monitored battery */
	s2mu004_set_float(priv, priv->float_mv_default);
	/* top-off currents from the monitored battery */
	regmap_update_bits(priv->regmap, S2MU004_REG_SC_CTRL11,
			   S2MU004_TOPOFF1_MASK | S2MU004_TOPOFF2_MASK,
			   ((priv->topoff1_ma - 100) / 25) |
			   (((priv->topoff2_ma - 100) / 25) << 4));

	ret = devm_delayed_work_autocancel(dev, &priv->work, s2mu004_poll_work);
	if (ret)
		return ret;

	schedule_delayed_work(&priv->work, 0);

	return 0;
}

/*
 * Leave the charger in BUCK mode across reset: with SC_CTRL0 in CHG mode
 * at a reset, S-Boot on jackpot2lte ends up in a state that never reaches
 * Linux again until a power-key reset.  Linux enables charging again when
 * it comes back up.
 */
static void s2mu004_chgr_shutdown(struct platform_device *pdev)
{
	struct s2mu004_chgr *priv = platform_get_drvdata(pdev);

	if (!priv)
		return;

	cancel_delayed_work_sync(&priv->work);
	s2mu004_set_charging(priv, false);
}

static const struct platform_device_id s2mu004_chgr_id[] = {
	{ "s2mu004-charger" },
	{ }
};
MODULE_DEVICE_TABLE(platform, s2mu004_chgr_id);

static const struct of_device_id s2mu004_chgr_of_match[] = {
	{ .compatible = "samsung,s2mu004-charger" },
	{ }
};
MODULE_DEVICE_TABLE(of, s2mu004_chgr_of_match);

static struct platform_driver s2mu004_chgr_driver = {
	.driver = {
		.name = "s2mu004-charger",
		.of_match_table = s2mu004_chgr_of_match,
	},
	.probe = s2mu004_chgr_probe,
	.shutdown = s2mu004_chgr_shutdown,
	.id_table = s2mu004_chgr_id,
};
module_platform_driver(s2mu004_chgr_driver);

MODULE_DESCRIPTION("Samsung S2MU004 charger driver");
MODULE_LICENSE("GPL");
