// SPDX-License-Identifier: GPL-2.0
/*
 * Charger driver for the Samsung S2MU004 IF PMIC.
 *
 * Minimal mainline driver: configures safe charge parameters, reads the
 * MUIC BC1.2 result and charger status periodically, and reports a USB
 * power supply. No interrupts or OTG yet.
 */

#include <linux/bitfield.h>
#include <linux/devm-helpers.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/workqueue.h>

#include <linux/mfd/samsung/core.h>
#include <linux/mfd/samsung/s2mu004.h>

#define S2MU004_POLL_MS		2000
#define S2MU004_FLOAT_UV	4350000

struct s2mu004_chgr {
	struct device *dev;
	struct regmap *regmap;
	struct power_supply *psy;
	struct delayed_work work;
	struct mutex lock;

	int vbus;
	int usb_type;
	int status;
	int input_ma;
	int charge_ma;
	unsigned long last_rescan;
	unsigned int rescan_count;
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

static void s2mu004_poll_work(struct work_struct *work)
{
	struct s2mu004_chgr *priv = container_of(to_delayed_work(work),
						 struct s2mu004_chgr, work);
	unsigned int sts0, sts1, sts3, dev1, dev2, adc, chg_type, apple;
	int vbus, usb_type, status, in_ma, chg_ma;

	if (!regmap_read(priv->regmap, S2MU004_REG_SC_STATUS0, &sts0) &&
	    !regmap_read(priv->regmap, S2MU004_REG_SC_STATUS1, &sts1) &&
	    !regmap_read(priv->regmap, S2MU004_REG_SC_STATUS3, &sts3)) {
		unsigned int chgin = FIELD_GET(S2MU004_CHGIN_STATUS_MASK, sts0);

		s2mu004_read_muic(priv, &dev1, &dev2, &adc, &chg_type, &apple);

		vbus = (chgin == 0x3 || chgin == 0x5) ||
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

		if (!vbus) {
			usb_type = POWER_SUPPLY_USB_TYPE_UNKNOWN;
			in_ma = 500;
			chg_ma = 500;
			status = POWER_SUPPLY_STATUS_DISCHARGING;
		} else {
			usb_type = s2mu004_detect_usb_type(dev1, dev2,
							   chg_type, apple);
			switch (usb_type) {
			case POWER_SUPPLY_USB_TYPE_DCP:
				in_ma = 1500;
				chg_ma = 1800;
				break;
			case POWER_SUPPLY_USB_TYPE_CDP:
				in_ma = 1500;
				chg_ma = 1500;
				break;
			default:
				in_ma = 500;
				chg_ma = 500;
				break;
			}
			status = (chgin == 0x3 || chgin == 0x5) ?
				 POWER_SUPPLY_STATUS_CHARGING :
				 POWER_SUPPLY_STATUS_NOT_CHARGING;
		}

		if (vbus && (sts1 & (S2MU004_STATUS1_DONE | S2MU004_STATUS1_TOPOFF)) &&
		    !(sts1 & S2MU004_STATUS1_SELF_DISCHG))
			status = POWER_SUPPLY_STATUS_FULL;

		if (!vbus || in_ma != priv->input_ma)
			s2mu004_set_input(priv, in_ma);
		if (!vbus || chg_ma != priv->charge_ma)
			s2mu004_set_charge(priv, chg_ma);

		if (vbus != priv->vbus || usb_type != priv->usb_type ||
		    status != priv->status) {
			dev_info(priv->dev,
				 "cable change: vbus=%d usb=%d status=%d sts0=0x%02x sts1=0x%02x sts3=0x%02x dev1=0x%02x dev2=0x%02x adc=0x%02x chg_type=0x%02x apple=0x%02x\n",
				 vbus, usb_type, status, sts0, sts1, sts3,
				 dev1, dev2, adc, chg_type, apple);
			priv->vbus = vbus;
			priv->usb_type = usb_type;
			priv->status = status;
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
		val->intval = POWER_SUPPLY_HEALTH_GOOD;
		break;
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		val->intval = priv->input_ma * 1000;
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT:
		val->intval = priv->charge_ma * 1000;
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE:
		val->intval = S2MU004_FLOAT_UV;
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
	platform_set_drvdata(pdev, priv);

	ret = devm_mutex_init(dev, &priv->lock);
	if (ret)
		return ret;

	regmap_read(priv->regmap, S2MU004_REG_REV_ID, &rev);
	regmap_read(priv->regmap, S2MU004_REG_SC_CTRL0, &ctrl0);
	dev_info(dev, "S2MU004 rev 0x%02x ctrl0 0x%02x\n", rev, ctrl0);

	/* watchdog off, IVR recovery on */
	regmap_update_bits(priv->regmap, S2MU004_REG_SC_CTRL13,
			   S2MU004_CTRL13_WDT_EN | S2MU004_CTRL13_IVR_RECOVERY,
			   S2MU004_CTRL13_IVR_RECOVERY);
	/* float voltage 4.35 V */
	regmap_update_bits(priv->regmap, S2MU004_REG_SC_CTRL6,
			   S2MU004_VF_VBAT_MASK,
			   (S2MU004_FLOAT_UV / 1000 - 3900) / 10);
	/* top-off current: 350 mA / 175 mA */
	regmap_update_bits(priv->regmap, S2MU004_REG_SC_CTRL11,
			   S2MU004_TOPOFF1_MASK | S2MU004_TOPOFF2_MASK,
			   ((350 - 100) / 25) | (((175 - 100) / 25) << 4));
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
	priv->psy = devm_power_supply_register(dev, &s2mu004_chgr_desc, &cfg);
	if (IS_ERR(priv->psy))
		return dev_err_probe(dev, PTR_ERR(priv->psy),
				     "failed to register power supply\n");

	ret = devm_delayed_work_autocancel(dev, &priv->work, s2mu004_poll_work);
	if (ret)
		return ret;

	schedule_delayed_work(&priv->work, 0);

	return 0;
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
	.id_table = s2mu004_chgr_id,
};
module_platform_driver(s2mu004_chgr_driver);

MODULE_DESCRIPTION("Samsung S2MU004 charger driver");
MODULE_LICENSE("GPL");
