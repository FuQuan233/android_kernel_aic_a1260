// SPDX-License-Identifier: GPL-2.0-only
/* MT6572 BSP MT6323 charging and battery monitoring for the Jiabo Z1. */

#include <linux/alarmtimer.h>
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/mfd/mt6323/charger.h>
#include <linux/mfd/mt6323/registers.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/nvmem-consumer.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/suspend.h>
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
#define MT6323_VBAT_CV_4175MV	14
#define MT6323_CS_VTH		GENMASK(3, 0)
#define MT6323_CS_450MA		12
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
#define MT6323_BATTERY_FALLBACK_TEMP	250 /* 25 C, in tenths of a degree */

/* Charging temperature limits in tenths of a degree Celsius. */
#define Z1_CHARGE_MIN_TEMP	50
#define Z1_CHARGE_MAX_TEMP	400
#define Z1_BATTERY_MIN_MV	2500
#define Z1_BATTERY_MAX_MV	4500
#define Z1_PRECHARGE_MIN_MV	2900
#define Z1_PRECHARGE_MAX_MV	3400
#define Z1_CHARGE_CEILING_MV	4250
#define Z1_CC_TO_CV_MV		4050
#define Z1_RECHARGE_MV		4110
#define Z1_CHARGE_TAPER_MV	4160
#define Z1_CHARGE_TAPER_MA	70
#define Z1_CHARGE_TAPER_SEC	60
#define Z1_CHARGE_TAPER_SAMPLES	8
#define Z1_CHARGE_SENSE_MOHM	200
#define Z1_CHARGE_TIMEOUT_SEC	(24 * 60 * 60)
#define Z1_CV_TIMEOUT_SEC	(3 * 60 * 60)
#define Z1_CC_ACTIVE_SEC	9
#define Z1_CC_RELAX_SEC		1

enum mt6323_charge_stage {
	MT6323_CHARGE_PRE,
	MT6323_CHARGE_CC,
	MT6323_CHARGE_CV,
	MT6323_CHARGE_FULL,
	MT6323_CHARGE_TIMEOUT,
};

struct mt6323_battery_sample {
	int voltage_mv;
	int ntc_mv;
	int voltage_peak_mv;
	int voltage_min_mv;
	bool charging;
	bool present;
	bool valid;
};

struct mt6323_charger {
	struct device *dev;
	struct regmap *map;
	struct power_supply *psy;
	struct power_supply *battery;
	struct delayed_work work;
	struct alarm battery_alarm;
	struct mutex battery_lock;
	struct nvmem_cell *soc_cell;
	struct mt6323_gauge gauge;
	struct mt6323_battery_sample sample;
	time64_t battery_poll;
	time64_t taper_since;
	time64_t charge_started;
	time64_t cv_started;
	ktime_t suspend_boot;
	ktime_t suspend_awake;
	ktime_t battery_alarm_at;
	unsigned long cc_switch;
	int taper_vbat_sum;
	int taper_current_sum;
	unsigned int taper_samples;
	int irq;
	int suspend_ocv;
	int saved_soc;
	int battery_status;
	int battery_health;
	enum mt6323_charge_stage stage;
	enum power_supply_charge_type charge_type;
	bool online;
	bool battery_seen_off_usb;
	bool cc_relaxing;
	bool charge_enabled;
	bool firmware_charge;
	bool voltage_fault;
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

static int mt6323_charger_setup(struct mt6323_charger *chg)
{
	struct regmap *map = chg->map;
	static const struct {
		unsigned int reg, mask, val;
	} updates[] = {
		{ MT6323_CHR_CON1, MT6323_VCDT_HV_VTH,
		  FIELD_PREP_CONST(MT6323_VCDT_HV_VTH, MT6323_VCDT_HV_6V) },
		{ MT6323_CHR_CON0, MT6323_VCDT_HV_EN, MT6323_VCDT_HV_EN },
		/* Allow for the measured VBAT rise above the nominal CV setting. */
		{ MT6323_CHR_CON3, MT6323_VBAT_CV_VTH, MT6323_VBAT_CV_4175MV },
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
	unsigned int input, current_sel;
	int ret;

	ret = regmap_read(map, MT6323_CHR_CON0, &input);
	if (ret)
		return ret;
	ret = regmap_read(map, MT6323_CHR_CON4, &current_sel);
	if (ret)
		return ret;
	/* Keep the bootloader's verified charging path until VBAT is checked. */
	chg->firmware_charge = (input & (MT6323_CHRDET | MT6323_CHR_EN | MT6323_CSDAC_EN)) ==
			      (MT6323_CHRDET | MT6323_CHR_EN | MT6323_CSDAC_EN) &&
			      FIELD_GET(MT6323_CS_VTH, current_sel) == MT6323_CS_450MA;
	if (!chg->firmware_charge) {
		ret = regmap_clear_bits(map, MT6323_CHR_CON0, MT6323_CHR_EN | MT6323_CSDAC_EN);
		if (ret)
			return ret;
	}

	for (size_t i = 0; i < ARRAY_SIZE(updates); i++) {
		ret = regmap_update_bits(map, updates[i].reg, updates[i].mask, updates[i].val);
		if (ret)
			return ret;
	}
	return 0;
}

static int mt6323_charger_disable(struct mt6323_charger *chg)
{
	int ret;

	/* Keep the watchdog armed if disabling the power stage failed. */
	ret = regmap_clear_bits(chg->map, MT6323_CHR_CON0, MT6323_CHR_EN | MT6323_CSDAC_EN);
	if (ret)
		return ret;
	chg->charge_enabled = false;
	WRITE_ONCE(chg->firmware_charge, false);
	return regmap_clear_bits(chg->map, MT6323_CHR_CON13, MT6323_CHRWDT_EN);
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

static int mt6323_battery_read_voltage(struct mt6323_charger *chg,
				       struct mt6323_battery_sample *sample, int count)
{
	int mv, sum = 0, i;

	sample->voltage_min_mv = INT_MAX;
	for (i = 0; i < count; i++) {
		mv = mt6323_adc_read(chg->map, 7, MT6323_AUXADC_ADC0, 4);
		if (mv < 0)
			return mv;
		sample->voltage_peak_mv = max(sample->voltage_peak_mv, mv);
		sample->voltage_min_mv = min(sample->voltage_min_mv, mv);
		sum += mv;
	}
	sample->voltage_mv = sum / count;
	return 0;
}

static int mt6323_charger_check(struct mt6323_charger *chg,
				struct mt6323_battery_sample *sample, bool sample_due)
{
	unsigned int input, baton, ov;
	bool was_online = chg->online;
	int ret, count, temp;

	ret = regmap_read(chg->map, MT6323_CHR_CON0, &input);
	if (ret)
		return ret;
	WRITE_ONCE(chg->online, !!(input & MT6323_CHRDET));
	chg->charge_enabled = !!(input & MT6323_CHR_EN);
	if (!chg->online) {
		chg->voltage_fault = false;
		chg->stage = MT6323_CHARGE_PRE;
	}
	/* The PMIC charger watchdog needs servicing while VBUS is present. */
	if (chg->online != was_online) {
		if (chg->online) {
			chg->charge_started = ktime_get_boottime_seconds();
			pm_stay_awake(chg->dev);
		} else {
			pm_relax(chg->dev);
		}
	}
	if (!chg->online && !was_online && !sample_due)
		return 0;
	ret = regmap_read(chg->map, MT6323_CHR_CON7, &baton);
	if (ret)
		return ret;
	sample->present = !(baton & MT6323_BATON_UNDET);
	if (!sample->present) {
		if (chg->stage != MT6323_CHARGE_TIMEOUT)
			chg->stage = MT6323_CHARGE_PRE;

		/*
		 * BATON senses the NTC. VBAT can establish battery presence
		 * for reporting on battery power, or corroborate an earlier
		 * observation after USB insertion. Never use this to charge.
		 */
		if (chg->charge_enabled)
			return 0;
		if (!chg->online || chg->battery_seen_off_usb) {
			ret = mt6323_battery_read_voltage(chg, sample, 5);
			if (ret)
				return ret;
			sample->present = sample->voltage_min_mv >= Z1_BATTERY_MIN_MV &&
					  sample->voltage_peak_mv <= Z1_BATTERY_MAX_MV;
			chg->battery_seen_off_usb = sample->present;
			if (!sample->present)
				sample->voltage_mv = 0;
		}
		sample->valid = true;
		return 0;
	}

	sample->ntc_mv = mt6323_adc_read(chg->map, 5, MT6323_AUXADC_ADC3, 1);
	sample->charging = chg->charge_enabled;
	count = !chg->gauge.ready ? 5 : sample_due ? 15 : 1;
	ret = mt6323_battery_read_voltage(chg, sample, count);
	if (ret)
		return ret;
	sample->valid = sample->voltage_mv >= Z1_BATTERY_MIN_MV &&
			sample->voltage_mv <= Z1_BATTERY_MAX_MV;
	if (!chg->online)
		chg->battery_seen_off_usb = sample->valid;
	if (sample->ntc_mv < 0)
		return sample->ntc_mv;
	if (!chg->online || chg->voltage_fault)
		return 0;

	ret = regmap_read(chg->map, MT6323_CHR_CON6, &ov);
	if (ret)
		return ret;
	/* Stop above the CV range even if the PMIC's 4.3 V trip has not fired. */
	if ((ov & MT6323_VBAT_OV_DET) || sample->voltage_peak_mv >= Z1_CHARGE_CEILING_MV) {
		chg->voltage_fault = true;
		dev_warn(chg->dev, "charging suspended until USB removal: VBAT %d mV, PMIC overvoltage=%u\n",
			 sample->voltage_peak_mv, !!(ov & MT6323_VBAT_OV_DET));
		return 0;
	}
	if (!sample->valid || (input & MT6323_VCDT_HV_DET))
		return 0;

	if (!mt6323_gauge_ntc_valid(sample->ntc_mv))
		return 0;
	temp = mt6323_gauge_temp(sample->ntc_mv);
	if (temp < Z1_CHARGE_MIN_TEMP || temp > Z1_CHARGE_MAX_TEMP)
		return 0;

	return sample->voltage_mv >= Z1_PRECHARGE_MIN_MV;
}

static void mt6323_charger_reset_taper(struct mt6323_charger *chg)
{
	chg->taper_since = 0;
	chg->taper_vbat_sum = 0;
	chg->taper_current_sum = 0;
	chg->taper_samples = 0;
}

static bool mt6323_charger_full(struct mt6323_charger *chg, int mv,
			       time64_t now)
{
	int isense_mv, current_ma;

	if (mv <= Z1_RECHARGE_MV || !chg->charge_enabled)
		goto reset;

	/* The BSP measures charge current across the 200 mOhm shunt. */
	isense_mv = mt6323_adc_read(chg->map, 6, MT6323_AUXADC_ADC1, 4);
	if (isense_mv < 2500 || isense_mv > 4500)
		goto reset;
	current_ma = (isense_mv - mv) * 1000 / Z1_CHARGE_SENSE_MOHM;

	/* Load can change between the two ADC conversions. Average both values
	 * before testing whether the charger is in the CV taper.
	 */
	chg->taper_vbat_sum += mv;
	chg->taper_current_sum += current_ma;
	if (++chg->taper_samples < Z1_CHARGE_TAPER_SAMPLES)
		return false;
	mv = chg->taper_vbat_sum / Z1_CHARGE_TAPER_SAMPLES;
	current_ma = chg->taper_current_sum / Z1_CHARGE_TAPER_SAMPLES;
	chg->taper_vbat_sum = 0;
	chg->taper_current_sum = 0;
	chg->taper_samples = 0;
	dev_dbg(chg->dev, "charge taper: VBAT %d mV, %d mA\n", mv, current_ma);

	/* Require a sustained current taper near the hardware CV limit. */
	if (mv < Z1_CHARGE_TAPER_MV || current_ma < -20 ||
	    current_ma > Z1_CHARGE_TAPER_MA)
		goto reset;
	if (!chg->taper_since)
		chg->taper_since = now;
	if (now - chg->taper_since < Z1_CHARGE_TAPER_SEC)
		return false;

	chg->taper_since = 0;
	dev_info(chg->dev, "charge complete after taper: %d mV, %d mA\n",
		 mv, current_ma);
	return true;

reset:
	mt6323_charger_reset_taper(chg);
	return false;
}

static int mt6323_battery_status(struct mt6323_charger *chg, bool present)
{
	if (!present)
		return POWER_SUPPLY_STATUS_UNKNOWN;
	if (!chg->online)
		return POWER_SUPPLY_STATUS_DISCHARGING;
	if (chg->charge_type != POWER_SUPPLY_CHARGE_TYPE_NONE)
		return POWER_SUPPLY_STATUS_CHARGING;
	if (chg->stage == MT6323_CHARGE_FULL && !chg->voltage_fault)
		return POWER_SUPPLY_STATUS_FULL;
	return POWER_SUPPLY_STATUS_NOT_CHARGING;
}

static int mt6323_battery_ocv(struct mt6323_charger *chg)
{
	unsigned int raw;

	/* ADC8 is the PMIC wakeup OCV, with the BSP's +8 mV trim. */
	if (regmap_read(chg->map, MT6323_AUXADC_ADC8, &raw) || !(raw & MT6323_AUXADC_READY))
		return 0;
	return FIELD_GET(MT6323_AUXADC_VALUE, raw) * 7200 / 32768 + 8;
}

static void mt6323_battery_update(struct mt6323_charger *chg,
				  const struct mt6323_battery_sample *sample,
				  time64_t now)
{
	struct mt6323_gauge *gauge = &chg->gauge;
	time64_t boot_now = ktime_get_boottime_seconds();
	time64_t sleep_sec;
	int ocv, anchor, spread, temp = MT6323_BATTERY_FALLBACK_TEMP;
	u8 soc;
	int ret;

	mutex_lock(&chg->battery_lock);
	chg->sample = *sample;
	chg->battery_status = mt6323_battery_status(chg, sample->present);
	chg->battery_health = POWER_SUPPLY_HEALTH_GOOD;
	if (!sample->present) {
		chg->battery_health = POWER_SUPPLY_HEALTH_UNKNOWN;
		gauge->ready = false;
		goto out;
	}

	if (mt6323_gauge_ntc_valid(sample->ntc_mv))
		temp = mt6323_gauge_temp(sample->ntc_mv);
	else
		chg->battery_health = POWER_SUPPLY_HEALTH_UNKNOWN;
	if (chg->voltage_fault)
		chg->battery_health = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
	else if (temp < Z1_CHARGE_MIN_TEMP)
		chg->battery_health = POWER_SUPPLY_HEALTH_COLD;
	else if (temp > Z1_CHARGE_MAX_TEMP)
		chg->battery_health = POWER_SUPPLY_HEALTH_OVERHEAT;
	else if (chg->stage == MT6323_CHARGE_TIMEOUT)
		chg->battery_health = POWER_SUPPLY_HEALTH_SAFETY_TIMER_EXPIRE;

	if (!gauge->ready) {
		chg->saved_soc = -1;
		if (chg->soc_cell) {
			ret = nvmem_cell_read_u8(chg->dev, "soc", &soc);
			if (!ret)
				chg->saved_soc = soc;
			else
				dev_warn_ratelimited(chg->dev, "cannot read RTC SOC: %d\n", ret);
		}
		ocv = mt6323_battery_ocv(chg);
		mt6323_gauge_seed(gauge, now, boot_now, sample->voltage_mv,
				  ocv, temp, chg->saved_soc);
		dev_info(chg->dev, "BSP OAM gauge: %d%%, VBAT %d mV, wakeup OCV %d mV, RTC SOC %d, Qmax %d mAh\n",
			 gauge->capacity, sample->voltage_mv, ocv, chg->saved_soc, gauge->qmax_mah);
	} else {
		ocv = gauge->sleep_ocv;
		sleep_sec = gauge->sleep_sec;
		spread = sample->voltage_peak_mv - sample->voltage_min_mv;
		mt6323_gauge_build_curve(gauge, temp / 10);
		anchor = mt6323_gauge_reconcile_sleep(gauge, sample->voltage_mv, spread,
						     chg->online, sample->charging);
		if (anchor)
			dev_info(chg->dev,
				 "standby gauge: %lld s, %s anchor %d mV, VBAT %d mV, target SOC %d%%\n",
				 sleep_sec, anchor == ocv ? "PMIC OCV" : "relaxed VBAT",
				 anchor, sample->voltage_mv, 100 - gauge->d5);
		if (chg->online)
			gauge->sleep_sec = 0;
		mt6323_gauge_update(gauge, now, boot_now, sample->voltage_mv, chg->online,
				    chg->battery_status == POWER_SUPPLY_STATUS_CHARGING,
				    chg->battery_status == POWER_SUPPLY_STATUS_FULL);
	}

	soc = gauge->capacity;
	if (chg->soc_cell && soc != chg->saved_soc) {
		ret = nvmem_cell_write(chg->soc_cell, &soc, sizeof(soc));
		if (ret < 0)
			dev_warn_ratelimited(chg->dev, "cannot save RTC SOC: %d\n", ret);
		else
			chg->saved_soc = soc;
	}
out:
	mutex_unlock(&chg->battery_lock);
	power_supply_changed(chg->battery);
}

static bool mt6323_charger_advance(struct mt6323_charger *chg, int mv, time64_t now)
{
	if (chg->stage == MT6323_CHARGE_FULL) {
		if (mv >= Z1_RECHARGE_MV)
			return false;
		chg->stage = MT6323_CHARGE_CC;
		chg->charge_started = now;
	}

	if (chg->stage == MT6323_CHARGE_TIMEOUT)
		return false;
	if (now - chg->charge_started >= Z1_CHARGE_TIMEOUT_SEC ||
	    (chg->stage == MT6323_CHARGE_CV && now - chg->cv_started >= Z1_CV_TIMEOUT_SEC)) {
		chg->stage = MT6323_CHARGE_TIMEOUT;
		dev_warn(chg->dev, "charge timer expired at %d mV\n", mv);
		return false;
	}
	if (mv <= Z1_PRECHARGE_MAX_MV) {
		chg->stage = MT6323_CHARGE_PRE;
	} else if (chg->stage != MT6323_CHARGE_CV) {
		chg->stage = MT6323_CHARGE_CC;
		if (mv > Z1_CC_TO_CV_MV) {
			chg->stage = MT6323_CHARGE_CV;
			chg->cv_started = now;
		}
	}

	if (chg->stage != MT6323_CHARGE_CV)
		return true;
	if (!mt6323_charger_full(chg, mv, now))
		return true;
	chg->stage = MT6323_CHARGE_FULL;
	return false;
}

static int mt6323_charger_enable(struct mt6323_charger *chg)
{
	unsigned int current_sel = chg->firmware_charge ? MT6323_CS_450MA : MT6323_CS_200MA;
	int ret;

	ret = regmap_update_bits(chg->map, MT6323_CHR_CON4, MT6323_CS_VTH, current_sel);
	if (!ret)
		ret = mt6323_charger_feed(chg);
	if (!ret)
		ret = regmap_set_bits(chg->map, MT6323_CHR_CON0, MT6323_CHR_EN | MT6323_CSDAC_EN);
	if (!ret)
		chg->charge_enabled = true;
	return ret;
}

static void mt6323_battery_alarm(struct alarm *alarm, ktime_t now)
{
	struct mt6323_charger *chg = container_of(alarm, struct mt6323_charger, battery_alarm);

	pm_wakeup_event(chg->dev, 500);
	mod_delayed_work(system_freezable_wq, &chg->work, 0);
}

static void mt6323_battery_schedule_alarm(struct mt6323_charger *chg,
					  const struct mt6323_battery_sample *sample)
{
	ktime_t now = ktime_get_boottime(), deadline;
	int seconds;

	if (chg->online || (sample->valid && !sample->present)) {
		if (chg->battery_alarm_at) {
			alarm_cancel(&chg->battery_alarm);
			chg->battery_alarm_at = 0;
		}
		return;
	}
	if (!sample->valid)
		return;

	if (sample->voltage_mv >= 3600)
		seconds = 90 * 60;
	else if (sample->voltage_mv >= 3500)
		seconds = 5 * 60;
	else
		seconds = 30;
	deadline = ktime_add_ns(now, (u64)seconds * NSEC_PER_SEC);

	/* Repeated awake polls must not push the alarm out indefinitely. */
	if (chg->battery_alarm_at > now && chg->battery_alarm_at <= deadline)
		return;
	chg->battery_alarm_at = deadline;
	alarm_start(&chg->battery_alarm, deadline);
}

static void mt6323_charger_work(struct work_struct *work)
{
	struct mt6323_charger *chg = container_of(to_delayed_work(work),
						 struct mt6323_charger, work);
	enum power_supply_charge_type old_type = chg->charge_type;
	bool was_online = chg->online, was_fault = chg->voltage_fault;
	bool had_firmware_charge = chg->firmware_charge;
	enum mt6323_charge_stage old_stage = chg->stage;
	time64_t now = ktime_get_seconds();
	struct mt6323_battery_sample sample = {};
	bool sample_due = now >= chg->battery_poll;
	bool relax_done = chg->cc_relaxing && time_after_eq(jiffies, chg->cc_switch);
	bool allow_charge, seed_relax;
	unsigned long delay = HZ;
	int ret, disable_ret;

	sample_due |= relax_done;
	ret = mt6323_charger_check(chg, &sample, sample_due);
	allow_charge = ret > 0 &&
		mt6323_charger_advance(chg, sample.voltage_mv, ktime_get_boottime_seconds());
	if (ret > 0)
		ret = 0;

	/* Sample the relaxed cell after relinquishing high-current LK charging. */
	seed_relax = had_firmware_charge && !chg->gauge.ready &&
		(!allow_charge || sample.voltage_mv > Z1_PRECHARGE_MAX_MV);
	allow_charge &= !seed_relax;
	if (sample.voltage_mv > Z1_PRECHARGE_MAX_MV)
		WRITE_ONCE(chg->firmware_charge, false);

	/* Below 3.4 V keep the precharge uninterrupted so a flat pack can boot. */
	if (allow_charge && chg->stage == MT6323_CHARGE_CC) {
		if (relax_done) {
			chg->cc_relaxing = false;
			chg->cc_switch = 0;
		} else if (!chg->cc_relaxing && chg->cc_switch &&
			   time_after_eq(jiffies, chg->cc_switch)) {
			chg->cc_relaxing = true;
			chg->cc_switch = jiffies + Z1_CC_RELAX_SEC * HZ;
			if (chg->charge_enabled)
				ret = mt6323_charger_disable(chg);
		}
	} else {
		chg->cc_relaxing = false;
		chg->cc_switch = 0;
	}

	if (allow_charge && !chg->cc_relaxing) {
		ret = mt6323_charger_enable(chg);
		if (!ret) {
			WRITE_ONCE(chg->charge_type, chg->stage == MT6323_CHARGE_PRE ?
				   POWER_SUPPLY_CHARGE_TYPE_TRICKLE :
				   POWER_SUPPLY_CHARGE_TYPE_STANDARD);
			if (chg->stage == MT6323_CHARGE_CC && !chg->cc_switch)
				chg->cc_switch = jiffies + Z1_CC_ACTIVE_SEC * HZ;
		}
	}

	if (!allow_charge || ret < 0) {
		if (chg->charge_enabled || had_firmware_charge || ret < 0) {
			disable_ret = mt6323_charger_disable(chg);
			ret = ret ?: disable_ret;
		}
		WRITE_ONCE(chg->charge_type, POWER_SUPPLY_CHARGE_TYPE_NONE);
		mt6323_charger_reset_taper(chg);
	}
	if (ret < 0) {
		chg->cc_relaxing = false;
		chg->cc_switch = 0;
		dev_warn_ratelimited(chg->dev, "charger handling failed: %d\n", ret);
	}

	if (seed_relax)
		sample.valid = false;
	if (sample.valid && (!chg->cc_relaxing || was_online != chg->online) &&
	    (sample_due || was_online != chg->online || was_fault != chg->voltage_fault ||
	     old_stage != chg->stage ||
	     chg->battery_status != mt6323_battery_status(chg, sample.present))) {
		chg->battery_poll = now + MT6323_GAUGE_PERIOD_SEC;
		mt6323_battery_update(chg, &sample, now);
	}
	mt6323_battery_schedule_alarm(chg, &sample);
	if (was_online != chg->online || old_type != chg->charge_type ||
	    had_firmware_charge != chg->firmware_charge) {
		dev_info(chg->dev, "charge current limit %d mA (battery %d mV)\n",
			 chg->charge_type == POWER_SUPPLY_CHARGE_TYPE_NONE ? 0 :
			 chg->firmware_charge ? 450 : 200, sample.voltage_mv);
		power_supply_changed(chg->psy);
	}
	/* CHRDET wakes the worker immediately on a cable change. */
	if (!chg->online && chg->irq > 0 && chg->gauge.ready)
		delay = MT6323_GAUGE_PERIOD_SEC * HZ;
	if (chg->cc_switch && time_after(chg->cc_switch, jiffies))
		delay = min(delay, chg->cc_switch - jiffies);
	queue_delayed_work(system_freezable_wq, &chg->work, delay);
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
		val->intval = READ_ONCE(chg->charge_type) != POWER_SUPPLY_CHARGE_TYPE_NONE ?
			      POWER_SUPPLY_STATUS_CHARGING : POWER_SUPPLY_STATUS_NOT_CHARGING;
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_TYPE:
		val->intval = READ_ONCE(chg->charge_type);
		return 0;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX:
		val->intval = READ_ONCE(chg->firmware_charge) ? 450000 : 200000;
		return 0;
	default:
		return -EINVAL;
	}
}

static const enum power_supply_property mt6323_charger_properties[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_CHARGE_TYPE,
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
	case POWER_SUPPLY_PROP_HEALTH:
		val->intval = chg->battery_health;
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
		if (!chg->sample.present)
			ret = -ENODATA;
		else if (!mt6323_gauge_ntc_valid(chg->sample.ntc_mv))
			/* Report a fallback while charging still requires a valid NTC sample. */
			val->intval = MT6323_BATTERY_FALLBACK_TEMP;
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
	POWER_SUPPLY_PROP_HEALTH,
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
	if (chg->irq > 0)
		disable_irq(chg->irq);
	disable_delayed_work_sync(&chg->work);
	alarm_cancel(&chg->battery_alarm);
	mt6323_charger_disable(chg);
	pm_relax(chg->dev);
}

static int mt6323_charger_suspend(struct device *dev)
{
	struct mt6323_charger *chg = dev_get_drvdata(dev);
	unsigned int input;
	int ret;

	cancel_delayed_work_sync(&chg->work);
	/* CHRDET may change after the last poll and before suspend starts. */
	ret = regmap_read(chg->map, MT6323_CHR_CON0, &input);
	if (ret || (input & MT6323_CHRDET)) {
		queue_delayed_work(system_freezable_wq, &chg->work, 0);
		return ret ?: -EBUSY;
	}

	ret = mt6323_charger_disable(chg);
	if (ret) {
		queue_delayed_work(system_freezable_wq, &chg->work, 0);
		return ret;
	}
	if (chg->irq > 0 && device_may_wakeup(dev)) {
		ret = enable_irq_wake(chg->irq);
		if (ret) {
			queue_delayed_work(system_freezable_wq, &chg->work, 0);
			return ret;
		}
	}
	chg->suspend_ocv = mt6323_battery_ocv(chg);
	chg->suspend_boot = ktime_get_boottime();
	chg->suspend_awake = ktime_get();
	return 0;
}

static int mt6323_charger_resume(struct device *dev)
{
	struct mt6323_charger *chg = dev_get_drvdata(dev);
	time64_t sleep_sec;
	ktime_t slept;
	int ocv;

	if (chg->irq > 0 && device_may_wakeup(dev))
		disable_irq_wake(chg->irq);
	slept = (ktime_get_boottime() - chg->suspend_boot) -
		(ktime_get() - chg->suspend_awake);
	if (slept >= NSEC_PER_SEC) {
		mutex_lock(&chg->battery_lock);
		sleep_sec = chg->gauge.sleep_sec;
		ocv = mt6323_battery_ocv(chg);
		mt6323_gauge_resume(&chg->gauge, ktime_divns(slept, NSEC_PER_SEC),
				    chg->suspend_ocv, ocv);
		if (sleep_sec < MT6323_SLEEP_REBASE_SEC &&
		    chg->gauge.sleep_sec >= MT6323_SLEEP_REBASE_SEC)
			dev_info(dev, "standby gauge: accumulated %lld s, OCV %d -> %d mV\n",
				 chg->gauge.sleep_sec, chg->suspend_ocv, ocv);
		mutex_unlock(&chg->battery_lock);
	}
	chg->battery_poll = 0;
	queue_delayed_work(system_freezable_wq, &chg->work, 0);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(mt6323_charger_pm_ops, mt6323_charger_suspend,
				mt6323_charger_resume);

/* Called from USB late suspend, after the charger has armed CHRDET. */
bool mt6323_charger_usb_sleep_ready(struct device *dev)
{
	struct mt6323_charger *chg = dev_get_drvdata(dev);
	struct irq_data *irq;
	unsigned int input;

	if (!chg || chg->irq <= 0)
		return false;

	irq = irq_get_irq_data(chg->irq);
	return irq && irqd_is_wakeup_set(irq) &&
		!regmap_read(chg->map, MT6323_CHR_CON0, &input) &&
		!(input & MT6323_CHRDET);
}
EXPORT_SYMBOL_GPL(mt6323_charger_usb_sleep_ready);

static irqreturn_t mt6323_charger_irq_thread(int irq, void *data)
{
	struct mt6323_charger *chg = data;

	/* Catch insertion before the PMIC's suspend wake mask takes effect. */
	if (device_may_wakeup(chg->dev))
		pm_system_wakeup();
	mod_delayed_work(system_freezable_wq, &chg->work, 0);
	return IRQ_HANDLED;
}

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
	chg->battery_health = POWER_SUPPLY_HEALTH_UNKNOWN;
	chg->charge_type = POWER_SUPPLY_CHARGE_TYPE_NONE;
	chg->map = dev_get_regmap(dev->parent, NULL);
	if (!chg->map)
		return -ENODEV;
	ret = regmap_read(chg->map, MT6323_CID, &id);
	if (ret)
		return ret;
	if ((id & 0xff) != 0x23)
		return dev_err_probe(dev, -ENODEV, "unexpected PMIC ID %#x\n", id);

	chg->irq = platform_get_irq_optional(pdev, 0);
	if (chg->irq < 0 && chg->irq != -ENXIO)
		return dev_err_probe(dev, chg->irq, "Cannot get CHRDET IRQ\n");

	chg->soc_cell = devm_nvmem_cell_get(dev, "soc");
	if (IS_ERR(chg->soc_cell)) {
		ret = PTR_ERR(chg->soc_cell);
		if (ret != -ENOENT && ret != -EOPNOTSUPP)
			return dev_err_probe(dev, ret, "Cannot get RTC SOC cell\n");
		chg->soc_cell = NULL;
	}

	ret = mt6323_charger_setup(chg);
	if (ret) {
		dev_err_probe(dev, ret, "charger configuration failed\n");
		goto disable_firmware_charge;
	}

	ret = devm_device_init_wakeup(dev);
	if (ret)
		goto disable_firmware_charge;
	cfg.drv_data = chg;
	cfg.fwnode = dev_fwnode(dev);
	chg->psy = devm_power_supply_register(dev, &mt6323_charger_desc, &cfg);
	if (IS_ERR(chg->psy)) {
		ret = PTR_ERR(chg->psy);
		goto disable_firmware_charge;
	}
	chg->battery = devm_power_supply_register(dev, &mt6323_battery_desc, &cfg);
	if (IS_ERR(chg->battery)) {
		ret = PTR_ERR(chg->battery);
		goto disable_firmware_charge;
	}

	platform_set_drvdata(pdev, chg);
	INIT_DELAYED_WORK(&chg->work, mt6323_charger_work);
	alarm_init(&chg->battery_alarm, ALARM_BOOTTIME, mt6323_battery_alarm);
	if (chg->irq > 0) {
		ret = devm_request_threaded_irq(dev, chg->irq, NULL,
						mt6323_charger_irq_thread,
						IRQF_ONESHOT, "mt6323-chrdet", chg);
		if (ret) {
			dev_err_probe(dev, ret, "Cannot request CHRDET IRQ\n");
			goto disable_firmware_charge;
		}
	}
	queue_delayed_work(system_freezable_wq, &chg->work, 0);
	return 0;

disable_firmware_charge:
	if (chg->firmware_charge)
		mt6323_charger_disable(chg);
	return ret;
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
