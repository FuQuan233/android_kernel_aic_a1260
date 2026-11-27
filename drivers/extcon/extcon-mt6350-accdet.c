// SPDX-License-Identifier: GPL-2.0-only
/* A1260 MT6350 ACCDET with the board's AP GPIO3 insertion detector. */
#include <linux/delay.h>
#include <linux/extcon-provider.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/input.h>
#include <linux/mfd/mt6397/core.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/workqueue.h>

#define ACC_CTRL 0x77c
#define ACC_SWCTRL 0x77e
#define ACC_IRQ 0x790
#define ACC_STATE 0x794

struct mt6350_accdet {
	struct device *dev;
	struct regmap *map;
	struct gpio_desc *insert;
	struct extcon_dev *edev;
	struct input_dev *input;
	struct delayed_work work;
	struct mutex lock;
	bool inserted, headset, classified, enabled;
	unsigned int retries;
	int gpio_irq, pmic_irq;
};

static const unsigned int mt6350_accdet_cables[] = {
	EXTCON_JACK_HEADPHONE, EXTCON_JACK_MICROPHONE, EXTCON_NONE,
};

static int mt6350_accdet_ack(struct mt6350_accdet *acc)
{
	unsigned int value;
	int ret;

	ret = regmap_update_bits(acc->map, ACC_IRQ, BIT(8), BIT(8));
	if (!ret)
		ret = regmap_read_poll_timeout(acc->map, ACC_IRQ, value,
					      !(value & BIT(0)), 100, 10000);
	regmap_update_bits(acc->map, ACC_IRQ, BIT(8), 0);
	return ret;
}

static void mt6350_accdet_off(struct mt6350_accdet *acc)
{
	if (!acc->enabled)
		return;
	regmap_update_bits(acc->map, ACC_CTRL, BIT(0), 0);
	regmap_update_bits(acc->map, ACC_SWCTRL, 0x77, 0);
	mt6350_accdet_ack(acc);
	regmap_write(acc->map, 0x10a, BIT(9));
	acc->enabled = false;
}

static int mt6350_accdet_on(struct mt6350_accdet *acc)
{
	static const struct reg_sequence seq[] = {
		{ 0x10c, BIT(9) }, { 0x116, BIT(4) }, { 0x118, BIT(4) },
		{ 0x77a, 0x1a10 }, { 0x780, 0x4ff }, { 0x782, 0x1ff },
		{ 0x784, 0x81f0 }, { 0x786, 0x800 }, { 0x788, 0x800 },
		{ 0x78c, 0x20 }, { ACC_SWCTRL, 0x77 }, { ACC_CTRL, 1 },
	};
	int ret;

	/* Never modify the parent MFD's cached interrupt enable registers. */
	acc->enabled = true;
	ret = regmap_multi_reg_write(acc->map, seq, ARRAY_SIZE(seq));
	if (ret)
		mt6350_accdet_off(acc);
	return ret;
}

static void mt6350_accdet_work(struct work_struct *work)
{
	struct mt6350_accdet *acc = container_of(to_delayed_work(work),
					       struct mt6350_accdet, work);
	unsigned int value, ab;
	int inserted, ret;

	mutex_lock(&acc->lock);
	inserted = gpiod_get_value_cansleep(acc->insert);
	if (inserted < 0)
		goto out;
	if (!inserted) {
		mt6350_accdet_off(acc);
		acc->inserted = false;
		acc->headset = false;
		acc->classified = false;
		acc->retries = 0;
		input_report_switch(acc->input, SW_HEADPHONE_INSERT, false);
		input_report_switch(acc->input, SW_MICROPHONE_INSERT, false);
		input_sync(acc->input);
		extcon_set_state(acc->edev, EXTCON_JACK_MICROPHONE, false);
		extcon_set_state(acc->edev, EXTCON_JACK_HEADPHONE, false);
		extcon_sync(acc->edev, EXTCON_JACK_MICROPHONE);
		extcon_sync(acc->edev, EXTCON_JACK_HEADPHONE);
		goto out;
	}
	if (!acc->inserted) {
		acc->inserted = true;
		acc->retries = 0;
		ret = mt6350_accdet_on(acc);
		if (ret) {
			acc->inserted = false;
			dev_err_ratelimited(acc->dev, "ACCDET enable failed: %d\n", ret);
			goto out;
		}
		mod_delayed_work(system_wq, &acc->work, msecs_to_jiffies(100));
		goto out;
	}
	if (acc->classified && acc->headset)
		goto out; /* AB0 is a button press, not a new 3-pole plug. */
	ret = regmap_read(acc->map, ACC_STATE, &value);
	if (ret)
		goto out;
	ab = (value >> 6) & 3;
	acc->retries++;
	if (ab <= 1 && (!acc->classified || ab == 1)) {
		acc->classified = true;
		acc->headset = ab == 1;
		if (acc->headset) {
			regmap_write(acc->map, 0x78c, 0x3c0);
			regmap_write(acc->map, 0x786, 0x400);
		}
		input_report_switch(acc->input, SW_HEADPHONE_INSERT, true);
		input_report_switch(acc->input, SW_MICROPHONE_INSERT, acc->headset);
		input_sync(acc->input);
		extcon_set_state(acc->edev, EXTCON_JACK_HEADPHONE, true);
		extcon_set_state(acc->edev, EXTCON_JACK_MICROPHONE, acc->headset);
		extcon_sync(acc->edev, EXTCON_JACK_HEADPHONE);
		extcon_sync(acc->edev, EXTCON_JACK_MICROPHONE);
		dev_info(acc->dev, "%s inserted (AB=%u)\n",
			 acc->headset ? "headset" : "headphone", ab);
	}
	/* Like the BSP's six-second micbias timer, allow AB1 to settle before
	 * stopping a provisional 3-pole detector. Its reset MEM_IN starts at 0.
	 */
	if (!acc->headset) {
		if (acc->retries < 60)
			mod_delayed_work(system_wq, &acc->work, msecs_to_jiffies(100));
		else
			mt6350_accdet_off(acc);
	}
out:
	mutex_unlock(&acc->lock);
}

static irqreturn_t mt6350_accdet_gpio_irq(int irq, void *data)
{
	struct mt6350_accdet *acc = data;
	int inserted = gpiod_get_value_cansleep(acc->insert);

	mod_delayed_work(system_wq, &acc->work,
			 msecs_to_jiffies(inserted > 0 ? 250 : 20));
	return IRQ_HANDLED;
}

static irqreturn_t mt6350_accdet_pmic_irq(int irq, void *data)
{
	struct mt6350_accdet *acc = data;
	int ret;

	mutex_lock(&acc->lock);
	ret = mt6350_accdet_ack(acc);
	mutex_unlock(&acc->lock);
	if (ret)
		dev_err_ratelimited(acc->dev, "ACCDET acknowledge: %d\n", ret);
	mod_delayed_work(system_wq, &acc->work, msecs_to_jiffies(30));
	return IRQ_HANDLED;
}

static void mt6350_accdet_cleanup(void *data)
{
	struct mt6350_accdet *acc = data;

	cancel_delayed_work_sync(&acc->work);
	mt6350_accdet_off(acc);
}

static int mt6350_accdet_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt6397_chip *chip = dev_get_drvdata(dev->parent);
	struct mt6350_accdet *acc;
	int ret;

	if (!chip || !chip->regmap)
		return -ENODEV;
	acc = devm_kzalloc(dev, sizeof(*acc), GFP_KERNEL);
	if (!acc)
		return -ENOMEM;
	acc->dev = dev;
	acc->map = chip->regmap;
	mutex_init(&acc->lock);
	INIT_DELAYED_WORK(&acc->work, mt6350_accdet_work);
	acc->insert = devm_gpiod_get(dev, "insert", GPIOD_IN);
	if (IS_ERR(acc->insert))
		return dev_err_probe(dev, PTR_ERR(acc->insert), "insertion GPIO\n");
	acc->edev = devm_extcon_dev_allocate(dev, mt6350_accdet_cables);
	if (IS_ERR(acc->edev))
		return PTR_ERR(acc->edev);
	ret = devm_extcon_dev_register(dev, acc->edev);
	if (ret)
		return ret;
	acc->input = devm_input_allocate_device(dev);
	if (!acc->input)
		return -ENOMEM;
	acc->input->name = "MT6350 Headset";
	acc->input->id.bustype = BUS_HOST;
	input_set_capability(acc->input, EV_SW, SW_HEADPHONE_INSERT);
	input_set_capability(acc->input, EV_SW, SW_MICROPHONE_INSERT);
	ret = input_register_device(acc->input);
	if (ret)
		return ret;
	acc->gpio_irq = gpiod_to_irq(acc->insert);
	if (acc->gpio_irq < 0)
		return acc->gpio_irq;
	acc->pmic_irq = platform_get_irq(pdev, 0);
	if (acc->pmic_irq < 0)
		return acc->pmic_irq;
	ret = devm_add_action_or_reset(dev, mt6350_accdet_cleanup, acc);
	if (ret)
		return ret;
	ret = devm_request_threaded_irq(dev, acc->pmic_irq, NULL,
		mt6350_accdet_pmic_irq, IRQF_ONESHOT, "mt6350-accdet", acc);
	if (ret)
		return ret;
	ret = devm_request_threaded_irq(dev, acc->gpio_irq, NULL,
		mt6350_accdet_gpio_irq, IRQF_ONESHOT | IRQF_TRIGGER_RISING |
		IRQF_TRIGGER_FALLING, "mt6350-headphone", acc);
	if (ret)
		return ret;
	mod_delayed_work(system_wq, &acc->work, msecs_to_jiffies(250));
	return 0;
}

static const struct of_device_id mt6350_accdet_match[] = {
	{ .compatible = "mediatek,mt6350-accdet" }, {}
};
MODULE_DEVICE_TABLE(of, mt6350_accdet_match);
static struct platform_driver mt6350_accdet_driver = {
	.probe = mt6350_accdet_probe,
	.driver = { .name = "mt6350-accdet", .of_match_table = mt6350_accdet_match },
};
module_platform_driver(mt6350_accdet_driver);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("MT6350 AP-EINT headphone detection");
