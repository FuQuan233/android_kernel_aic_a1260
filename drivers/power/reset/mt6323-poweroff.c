// SPDX-License-Identifier: GPL-2.0
/*
 * Power off through MediaTek PMIC
 *
 * Copyright (C) 2018 MediaTek Inc.
 *
 * Author: Sean Wang <sean.wang@mediatek.com>
 *
 */

#include <linux/err.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/mfd/mt6397/core.h>
#include <linux/mfd/mt6397/rtc.h>
#include <linux/mfd/mt6323/registers.h>
#include <linux/reboot.h>

#define MT6323_CHRDET		BIT(5)
#define MT6323_RTC_PROT		0x0036
#define MT6323_RTC_BBPU_PWREN	BIT(0)
#define MT6323_RTC_BBPU_AUTO	BIT(3)

struct mt6323_pwrc {
	struct device *dev;
	struct regmap *regmap;
	u32 base;
	bool mt6572;
};

static int mt6323_pwrc_write(struct mt6323_pwrc *pwrc, u32 reg, u32 value)
{
	unsigned int val;
	int ret;

	ret = regmap_write(pwrc->regmap, pwrc->base + reg, value);
	if (ret)
		return ret;
	ret = regmap_write(pwrc->regmap, pwrc->base + RTC_WRTGR_MT6323, 1);
	if (ret)
		return ret;

	if (pwrc->mt6572)
		return regmap_read_poll_timeout_atomic(pwrc->regmap,
				pwrc->base + RTC_BBPU, val, !(val & RTC_BBPU_CBUSY),
				MTK_RTC_POLL_DELAY_US, MTK_RTC_POLL_TIMEOUT);

	return regmap_read_poll_timeout(pwrc->regmap,
				pwrc->base + RTC_BBPU, val, !(val & RTC_BBPU_CBUSY),
				MTK_RTC_POLL_DELAY_US, MTK_RTC_POLL_TIMEOUT);
}

static int mt6323_do_pwroff(struct sys_off_data *data)
{
	struct mt6323_pwrc *pwrc = data->cb_data;
	unsigned int bbpu = RTC_BBPU_KEY;
	unsigned int charger;
	int ret;

	if (pwrc->mt6572) {
		/* Unlock RTC writes and keep alarm power-on enabled, as in LK. */
		ret = mt6323_pwrc_write(pwrc, MT6323_RTC_PROT, 0x586a);
		if (!ret)
			ret = mt6323_pwrc_write(pwrc, MT6323_RTC_PROT, 0x9136);
		if (ret) {
			dev_err(pwrc->dev, "failed to unlock RTC: %d\n", ret);
			return NOTIFY_DONE;
		}
		bbpu |= MT6323_RTC_BBPU_PWREN | MT6323_RTC_BBPU_AUTO;
	}

	dev_emerg(pwrc->dev, "dropping RTC BBPU power hold\n");
	ret = mt6323_pwrc_write(pwrc, RTC_BBPU, bbpu);
	if (ret)
		dev_err(pwrc->dev, "failed to write BBPU: %d\n", ret);

	/* Wait some time until system down, otherwise, notice with a warn */
	mdelay(1000);

	/* VBUS can keep the platform powered after PWRBB is released. */
	if (pwrc->mt6572 &&
	    !regmap_read(pwrc->regmap, MT6323_CHR_CON0, &charger) &&
	    (charger & MT6323_CHRDET)) {
		dev_emerg(pwrc->dev, "USB present, restarting into charger mode\n");
		do_kernel_restart("charger");
	}

	WARN_ONCE(1, "Unable to power off system\n");

	return NOTIFY_DONE;
}

static int mt6323_pwrc_probe(struct platform_device *pdev)
{
	struct mt6397_chip *mt6397_chip = dev_get_drvdata(pdev->dev.parent);
	struct mt6323_pwrc *pwrc;
	struct resource *res;
	int ret;

	pwrc = devm_kzalloc(&pdev->dev, sizeof(*pwrc), GFP_KERNEL);
	if (!pwrc)
		return -ENOMEM;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res)
		return -EINVAL;

	pwrc->base = res->start;
	pwrc->regmap = mt6397_chip->regmap;
	pwrc->dev = &pdev->dev;
	pwrc->mt6572 = of_device_is_compatible(pdev->dev.parent->parent->of_node,
					     "mediatek,mt6572-pwrap");

	ret = devm_register_sys_off_handler(pwrc->dev,
					    SYS_OFF_MODE_POWER_OFF,
					    SYS_OFF_PRIO_DEFAULT,
					    mt6323_do_pwroff,
					    pwrc);
	if (ret)
		return dev_err_probe(pwrc->dev, ret, "failed to register power-off handler\n");

	return 0;
}

static const struct of_device_id mt6323_pwrc_dt_match[] = {
	{ .compatible = "mediatek,mt6323-pwrc" },
	{},
};
MODULE_DEVICE_TABLE(of, mt6323_pwrc_dt_match);

static struct platform_driver mt6323_pwrc_driver = {
	.probe          = mt6323_pwrc_probe,
	.driver         = {
		.name   = "mt6323-pwrc",
		.of_match_table = mt6323_pwrc_dt_match,
	},
};

module_platform_driver(mt6323_pwrc_driver);

MODULE_DESCRIPTION("Poweroff driver for MT6323 PMIC");
MODULE_AUTHOR("Sean Wang <sean.wang@mediatek.com>");
