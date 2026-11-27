// SPDX-License-Identifier: GPL-2.0-only
/* MT6572 BSP MT6323 charging and battery monitoring for the Jiabo Z1. */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/ktime.h>
#include <linux/mfd/mt6323/registers.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/workqueue.h>

#include "mt6323-battery.h"

#define MT6323_VCDT_HV_EN	BIT(0)
#define MT6323_CSDAC_EN		BIT(3)
#define MT6323_CHR_EN		BIT(4)
#define MT6323_CHRDET		BIT(5)
#define MT6323_VCDT_HV_DET	BIT(7)
#define MT6323_VCDT_HV_VTH	GENMASK(7, 4)
#define MT6323_VCDT_HV_6V	9
#define MT6323_VBAT_CV_EN	BIT(1)
#define MT6323_CS_EN		BIT(3)
#define MT6323_VBAT_CV_VTH	GENMASK(4, 0)
#define MT6323_VBAT_CV_4200MV	0
#define MT6323_CS_VTH		GENMASK(3, 0)
#define MT6323_CS_200MA		14
#define MT6323_VBAT_OV_EN	BIT(0)
#define MT6323_VBAT_OV_VTH	GENMASK(3, 1)
#define MT6323_VBAT_OV_4300MV	1
#define MT6323_VBAT_OV_DET	BIT(6)
#define MT6323_BATON_EN		BIT(0)
#define MT6323_BATON_UNDET	BIT(12)
#define MT6323_CHRWDT_TD	GENMASK(3, 0)
#define MT6323_CHRWDT_EN	BIT(4)
#define MT6323_CHRWDT_WR	BIT(8)
#define MT6323_CHRWDT_FLAG_WR	BIT(1)
#define MT6323_USBDL_RST	BIT(2)
#define MT6323_USBDL_SET	BIT(3)
#define MT6323_CSDAC_STP_INC	GENMASK(2, 0)
#define MT6323_CSDAC_STP_DEC	GENMASK(6, 4)
#define MT6323_CSDAC_DLY	GENMASK(2, 0)
#define MT6323_CSDAC_STP	GENMASK(6, 4)
#define MT6323_LOW_ICH_DB	GENMASK(5, 0)
#define MT6323_VCDT_MODE	BIT(1)
#define MT6323_CSDAC_MODE	BIT(2)
#define MT6323_HWCV_EN		BIT(6)
#define MT6323_ULC_DET_EN	BIT(7)
#define MT6323_AUXADC_VBUF_EN	BIT(4)
#define MT6323_AUXADC_READY	BIT(15)
#define MT6323_AUXADC_VALUE	GENMASK(14, 0)
#define MT6323_AUXADC_VREF_MV	1800

/* The stock 10 kOhm curve places these bounds at about 5 and 40 C. */
#define Z1_NTC_PULLUP_OHMS	16900
#define Z1_NTC_MIN_OHMS		5834
#define Z1_NTC_MAX_OHMS		22021
#define MT6323_GAUGE_PERIOD_SEC	10

struct mt6323_battery_sample {
	int voltage_mv;
	int ntc_mv;
	bool present;
	bool valid;
};

struct mt6323_charger {
	struct device *dev;
	struct regmap *map;
	struct power_supply *psy;
	struct power_supply *battery;
	struct delayed_work work;
	struct mutex battery_lock;
	struct mt6323_gauge gauge;
	struct mt6323_battery_sample sample;
	time64_t battery_poll;
	int battery_status;
	bool online;
	bool charging;
	bool full;
};

static int mt6323_adc_read(struct regmap *map, unsigned int channel,
			  unsigned int reg, unsigned int gain)
{
	unsigned int val;
	int ret;

	ret = regmap_clear_bits(map, MT6323_AUXADC_CON22, BIT(channel));
	if (ret)
		return ret;
	ret = regmap_set_bits(map, MT6323_AUXADC_CON22, BIT(channel));
	if (ret)
		return ret;
	/* The BSP waits for the converter before checking the ready bit. */
	usleep_range(300, 500);
	ret = regmap_read_poll_timeout(map, reg, val, val & MT6323_AUXADC_READY,
				       500, 20000);
	if (ret)
		return ret;

	return FIELD_GET(MT6323_AUXADC_VALUE, val) * gain * MT6323_AUXADC_VREF_MV / 32768;
}

static int mt6323_charger_setup(struct regmap *map)
{
	static const struct {
		unsigned int reg, mask, val;
	} updates[] = {
		{ MT6323_CHR_CON0, MT6323_CHR_EN | MT6323_CSDAC_EN, 0 },
		{ MT6323_CHR_CON1, MT6323_VCDT_HV_VTH,
		  FIELD_PREP_CONST(MT6323_VCDT_HV_VTH, MT6323_VCDT_HV_6V) },
		{ MT6323_CHR_CON0, MT6323_VCDT_HV_EN, MT6323_VCDT_HV_EN },
		{ MT6323_CHR_CON3, MT6323_VBAT_CV_VTH, MT6323_VBAT_CV_4200MV },
		{ MT6323_CHR_CON4, MT6323_CS_VTH, MT6323_CS_200MA },
		{ MT6323_CHR_CON6, MT6323_VBAT_OV_EN | MT6323_VBAT_OV_VTH,
		  MT6323_VBAT_OV_EN | FIELD_PREP_CONST(MT6323_VBAT_OV_VTH, MT6323_VBAT_OV_4300MV) },
		{ MT6323_CHR_CON7, MT6323_BATON_EN, MT6323_BATON_EN },
		{ MT6323_CHR_CON16, MT6323_USBDL_RST | MT6323_USBDL_SET, MT6323_USBDL_RST },
		{ MT6323_CHR_CON20, MT6323_CSDAC_STP_INC | MT6323_CSDAC_STP_DEC,
		  FIELD_PREP_CONST(MT6323_CSDAC_STP_INC, 1) |
		  FIELD_PREP_CONST(MT6323_CSDAC_STP_DEC, 2) },
		{ MT6323_CHR_CON21, MT6323_CSDAC_DLY | MT6323_CSDAC_STP,
		  FIELD_PREP_CONST(MT6323_CSDAC_DLY, 4) | FIELD_PREP_CONST(MT6323_CSDAC_STP, 1) },
		{ MT6323_CHR_CON22, MT6323_LOW_ICH_DB, 1 },
		{ MT6323_CHR_CON23, MT6323_VCDT_MODE | MT6323_CSDAC_MODE |
		  MT6323_HWCV_EN | MT6323_ULC_DET_EN,
		  MT6323_CSDAC_MODE | MT6323_HWCV_EN | MT6323_ULC_DET_EN },
		{ MT6323_CHR_CON2, MT6323_VBAT_CV_EN | MT6323_CS_EN,
		  MT6323_VBAT_CV_EN | MT6323_CS_EN },
		{ MT6323_AUXADC_CON11, MT6323_AUXADC_VBUF_EN, MT6323_AUXADC_VBUF_EN },
	};
	int ret;

	for (size_t i = 0; i < ARRAY_SIZE(updates); i++) {
		ret = regmap_update_bits(map, updates[i].reg, updates[i].mask, updates[i].val);
		if (ret)
			return ret;
	}
	return 0;
}

static void mt6323_charger_disable(struct mt6323_charger *chg)
{
	/* Keep the watchdog armed if disabling the power stage failed. */
	if (!regmap_clear_bits(chg->map, MT6323_CHR_CON0, MT6323_CHR_EN | MT6323_CSDAC_EN))
		regmap_clear_bits(chg->map, MT6323_CHR_CON13, MT6323_CHRWDT_EN);
	WRITE_ONCE(chg->charging, false);
}

static int mt6323_charger_feed(struct mt6323_charger *chg)
{
	int ret;

	/* Timeout selector 0 is four seconds, as in the BSP. */
	ret = regmap_write_bits(chg->map, MT6323_CHR_CON13,
				MT6323_CHRWDT_TD | MT6323_CHRWDT_EN | MT6323_CHRWDT_WR,
				MT6323_CHRWDT_EN | MT6323_CHRWDT_WR);
	if (ret)
		return ret;
	return regmap_write_bits(chg->map, MT6323_CHR_CON15,
				 MT6323_CHRWDT_FLAG_WR, MT6323_CHRWDT_FLAG_WR);
}

static int mt6323_charger_check(struct mt6323_charger *chg,
				struct mt6323_battery_sample *sample,
				bool sample_due)
{
	unsigned int input, baton, ov, ntc;
	bool was_online = chg->online;
	int ret, sum, i;

	ret = regmap_read(chg->map, MT6323_CHR_CON0, &input);
	if (ret)
		return ret;
	WRITE_ONCE(chg->online, !!(input & MT6323_CHRDET));
	if (!chg->online && !was_online && !sample_due)
		return 0;
	ret = regmap_read(chg->map, MT6323_CHR_CON7, &baton);
	if (ret)
		return ret;
	sample->present = !(baton & MT6323_BATON_UNDET);
	if (!sample->present) {
		sample->valid = true;
		chg->full = false;
		return 0;
	}

	sample->ntc_mv = mt6323_adc_read(chg->map, 5, MT6323_AUXADC_ADC3, 1);
	if (sample->ntc_mv < 0)
		return sample->ntc_mv;
	sample->voltage_mv = mt6323_adc_read(chg->map, 7, MT6323_AUXADC_ADC0, 4);
	if (sample->voltage_mv < 0)
		return sample->voltage_mv;
	if (!chg->gauge.ready && sample_due) {
		sum = sample->voltage_mv;
		for (i = 1; i < 5; i++) {
			ret = mt6323_adc_read(chg->map, 7, MT6323_AUXADC_ADC0, 4);
			if (ret < 0)
				return ret;
			sum += ret;
		}
		sample->voltage_mv = sum / 5;
	}
	sample->valid = sample->voltage_mv >= 2500 && sample->voltage_mv <= 4500;
	if (!chg->online || (input & MT6323_VCDT_HV_DET))
		return 0;

	ret = regmap_read(chg->map, MT6323_CHR_CON6, &ov);
	if (ret)
		return ret;
	if (ov & MT6323_VBAT_OV_DET)
		return 0;

	if (!sample->ntc_mv || sample->ntc_mv >= MT6323_AUXADC_VREF_MV)
		return 0;
	ntc = Z1_NTC_PULLUP_OHMS * sample->ntc_mv / (MT6323_AUXADC_VREF_MV - sample->ntc_mv);
	if (ntc < Z1_NTC_MIN_OHMS || ntc > Z1_NTC_MAX_OHMS)
		return 0;

	if (sample->voltage_mv >= 4200)
		chg->full = true;
	else if (sample->voltage_mv <= 4100)
		chg->full = false;

	return sample->voltage_mv >= 3000 && !chg->full;
}

static int mt6323_battery_status(struct mt6323_charger *chg, bool present)
{
	if (!present)
		return POWER_SUPPLY_STATUS_UNKNOWN;
	if (!chg->online)
		return POWER_SUPPLY_STATUS_DISCHARGING;
	if (chg->charging)
		return POWER_SUPPLY_STATUS_CHARGING;
	return chg->full ? POWER_SUPPLY_STATUS_FULL : POWER_SUPPLY_STATUS_NOT_CHARGING;
}

static void mt6323_battery_update(struct mt6323_charger *chg,
				  const struct mt6323_battery_sample *sample,
				  time64_t now)
{
	struct mt6323_gauge *gauge = &chg->gauge;
	int ocv = sample->voltage_mv, temp = 250;
	unsigned int raw;
	bool seeding;

	mutex_lock(&chg->battery_lock);
	chg->sample = *sample;
	chg->battery_status = mt6323_battery_status(chg, sample->present);
	if (!sample->present) {
		gauge->ready = false;
		goto out;
	}
	if (sample->ntc_mv > 0 && sample->ntc_mv < MT6323_AUXADC_VREF_MV)
		temp = mt6323_gauge_temp(sample->ntc_mv);
	seeding = !gauge->ready;
	/* ADC8 is the internal PMIC charger wakeup OCV, with BSP +8 mV trim. */
	if (seeding && !regmap_read(chg->map, MT6323_AUXADC_ADC8, &raw) &&
	    (raw & MT6323_AUXADC_READY))
		ocv = FIELD_GET(MT6323_AUXADC_VALUE, raw) * 7200 / 32768 + 8;
	mt6323_gauge_update(gauge, now, sample->voltage_mv, ocv, temp,
			    chg->charging, chg->battery_status == POWER_SUPPLY_STATUS_FULL);
	if (seeding)
		dev_info(chg->dev, "BSP OAM battery gauge: %d%%, VBAT %d mV, wakeup OCV %d mV\n",
			 gauge->capacity, sample->voltage_mv, ocv);
out:
	mutex_unlock(&chg->battery_lock);
	power_supply_changed(chg->battery);
}

static void mt6323_charger_work(struct work_struct *work)
{
	struct mt6323_charger *chg = container_of(to_delayed_work(work),
						 struct mt6323_charger, work);
	bool was_online = chg->online;
	bool was_charging = chg->charging;
	time64_t now = ktime_get_seconds();
	struct mt6323_battery_sample sample = {};
	bool sample_due = now >= chg->battery_poll;
	int ret;

	ret = mt6323_charger_check(chg, &sample, sample_due);
	if (ret > 0) {
		ret = mt6323_charger_feed(chg);
		if (!ret)
			ret = regmap_set_bits(chg->map, MT6323_CHR_CON0,
					      MT6323_CHR_EN | MT6323_CSDAC_EN);
		if (!ret) {
			WRITE_ONCE(chg->charging, true);
			pm_wakeup_event(chg->dev, 2500);
		} else {
			mt6323_charger_disable(chg);
		}
	} else if (was_charging || ret < 0) {
		mt6323_charger_disable(chg);
	}
	if (ret < 0)
		dev_warn_ratelimited(chg->dev, "charger handling failed: %d\n", ret);
	if (was_charging != chg->charging)
		dev_info(chg->dev, "charging %s (battery %d mV)\n",
			 chg->charging ? "enabled" : "stopped", sample.voltage_mv);
	if (sample.valid && (sample_due || was_online != chg->online ||
			     chg->battery_status != mt6323_battery_status(chg, sample.present))) {
		chg->battery_poll = now + MT6323_GAUGE_PERIOD_SEC;
		mt6323_battery_update(chg, &sample, now);
	}
	if (was_online != chg->online || was_charging != chg->charging)
		power_supply_changed(chg->psy);

	queue_delayed_work(system_freezable_wq, &chg->work, HZ);
}

static int mt6323_charger_get_property(struct power_supply *psy,
				       enum power_supply_property prop,
				       union power_supply_propval *val)
{
	struct mt6323_charger *chg = power_supply_get_drvdata(psy);

	switch (prop) {
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = READ_ONCE(chg->online);
		return 0;
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = READ_ONCE(chg->charging) ? POWER_SUPPLY_STATUS_CHARGING :
						       POWER_SUPPLY_STATUS_NOT_CHARGING;
		return 0;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX:
		val->intval = 200000;
		return 0;
	default:
		return -EINVAL;
	}
}

static const enum power_supply_property mt6323_charger_properties[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX,
};

static const struct power_supply_desc mt6323_charger_desc = {
	.name = "mt6323-usb",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = mt6323_charger_properties,
	.num_properties = ARRAY_SIZE(mt6323_charger_properties),
	.get_property = mt6323_charger_get_property,
};

static int mt6323_battery_get_property(struct power_supply *psy,
				       enum power_supply_property prop,
				       union power_supply_propval *val)
{
	struct mt6323_charger *chg = power_supply_get_drvdata(psy);
	int ret = 0;

	mutex_lock(&chg->battery_lock);
	switch (prop) {
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = chg->sample.present;
		break;
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = chg->battery_status;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		if (!chg->gauge.ready)
			ret = -ENODATA;
		else
			val->intval = chg->gauge.capacity;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = chg->sample.voltage_mv * 1000;
		break;
	case POWER_SUPPLY_PROP_TEMP:
		if (chg->sample.ntc_mv <= 0 || chg->sample.ntc_mv >= MT6323_AUXADC_VREF_MV)
			ret = -ENODATA;
		else
			val->intval = mt6323_gauge_temp(chg->sample.ntc_mv);
		break;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LION;
		break;
	default:
		ret = -EINVAL;
		break;
	}
	mutex_unlock(&chg->battery_lock);
	return ret;
}

static const enum power_supply_property mt6323_battery_properties[] = {
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_TECHNOLOGY,
};

static const struct power_supply_desc mt6323_battery_desc = {
	.name = "mt6323-battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = mt6323_battery_properties,
	.num_properties = ARRAY_SIZE(mt6323_battery_properties),
	.get_property = mt6323_battery_get_property,
};

static void mt6323_charger_stop(struct mt6323_charger *chg)
{
	cancel_delayed_work_sync(&chg->work);
	mt6323_charger_disable(chg);
	pm_relax(chg->dev);
}

static int mt6323_charger_suspend(struct device *dev)
{
	mt6323_charger_stop(dev_get_drvdata(dev));
	return 0;
}

static int mt6323_charger_resume(struct device *dev)
{
	struct mt6323_charger *chg = dev_get_drvdata(dev);

	chg->battery_poll = 0;
	queue_delayed_work(system_freezable_wq, &chg->work, 0);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(mt6323_charger_pm_ops, mt6323_charger_suspend,
				mt6323_charger_resume);

static int mt6323_charger_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct power_supply_config cfg = {};
	struct mt6323_charger *chg;
	unsigned int id;
	int ret;

	chg = devm_kzalloc(dev, sizeof(*chg), GFP_KERNEL);
	if (!chg)
		return -ENOMEM;
	chg->dev = dev;
	mutex_init(&chg->battery_lock);
	chg->battery_status = POWER_SUPPLY_STATUS_UNKNOWN;
	chg->map = dev_get_regmap(dev->parent, NULL);
	if (!chg->map)
		return -ENODEV;
	ret = regmap_read(chg->map, MT6323_CID, &id);
	if (ret)
		return ret;
	if ((id & 0xff) != 0x23)
		return dev_err_probe(dev, -ENODEV, "unexpected PMIC ID %#x\n", id);

	ret = mt6323_charger_setup(chg->map);
	if (ret)
		return dev_err_probe(dev, ret, "charger configuration failed\n");

	ret = devm_device_init_wakeup(dev);
	if (ret)
		return ret;
	cfg.drv_data = chg;
	cfg.fwnode = dev_fwnode(dev);
	chg->psy = devm_power_supply_register(dev, &mt6323_charger_desc, &cfg);
	if (IS_ERR(chg->psy))
		return PTR_ERR(chg->psy);
	chg->battery = devm_power_supply_register(dev, &mt6323_battery_desc, &cfg);
	if (IS_ERR(chg->battery))
		return PTR_ERR(chg->battery);

	platform_set_drvdata(pdev, chg);
	INIT_DELAYED_WORK(&chg->work, mt6323_charger_work);
	queue_delayed_work(system_freezable_wq, &chg->work, 0);
	return 0;
}

static void mt6323_charger_shutdown(struct platform_device *pdev)
{
	mt6323_charger_stop(platform_get_drvdata(pdev));
}

static const struct of_device_id mt6323_charger_of_match[] = {
	{ .compatible = "jiabo,z1-mt6323-charger" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6323_charger_of_match);

static struct platform_driver mt6323_charger_driver = {
	.probe = mt6323_charger_probe,
	.remove = mt6323_charger_shutdown,
	.shutdown = mt6323_charger_shutdown,
	.driver = {
		.name = "mt6323-charger",
		.of_match_table = mt6323_charger_of_match,
		.pm = pm_sleep_ptr(&mt6323_charger_pm_ops),
	},
};
module_platform_driver(mt6323_charger_driver);

MODULE_DESCRIPTION("MT6323 USB charger and battery gauge for Jiabo Z1");
MODULE_LICENSE("GPL");
