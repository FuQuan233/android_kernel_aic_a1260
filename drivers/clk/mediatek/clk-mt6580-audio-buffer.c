// SPDX-License-Identifier: GPL-2.0-only
/* MT6580 BSP CLK_BUF_AUDIO: RF_CK_BUF_SEL[31], retained group bit 24. */
#include <linux/clk-provider.h>
#include <linux/io.h>
#include <linux/of_address.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>

#define RF_CK_BUF 0
#define RF_CK_BUF_SET 4
#define RF_CK_BUF_CLR 8
#define AUDIO_SEL BIT(31)
#define AUDIO_GRP BIT(24)

struct mt6580_audio_buffer {
	struct clk_hw hw;
	void __iomem *base;
};

static int mt6580_audio_buffer_enable(struct clk_hw *hw)
{
	struct mt6580_audio_buffer *buf = container_of(hw, typeof(*buf), hw);

	writel(AUDIO_SEL | AUDIO_GRP, buf->base + RF_CK_BUF_SET);
	return 0;
}

static void mt6580_audio_buffer_disable(struct clk_hw *hw)
{
	struct mt6580_audio_buffer *buf = container_of(hw, typeof(*buf), hw);

	writel(AUDIO_SEL, buf->base + RF_CK_BUF_CLR);
	writel(AUDIO_GRP, buf->base + RF_CK_BUF_SET);
}

static int mt6580_audio_buffer_is_enabled(struct clk_hw *hw)
{
	struct mt6580_audio_buffer *buf = container_of(hw, typeof(*buf), hw);

	return !!(readl(buf->base + RF_CK_BUF) & AUDIO_SEL);
}

static const struct clk_ops mt6580_audio_buffer_ops = {
	.enable = mt6580_audio_buffer_enable,
	.disable = mt6580_audio_buffer_disable,
	.is_enabled = mt6580_audio_buffer_is_enabled,
};

static int mt6580_audio_buffer_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct clk_parent_data parent = { .index = 0 };
	struct clk_init_data init = {
		.name = "mt6580_audio_buffer",
		.ops = &mt6580_audio_buffer_ops,
		.parent_data = &parent,
		.num_parents = 1,
	};
	struct mt6580_audio_buffer *buf;
	struct device_node *spm;
	struct resource res;
	int ret;

	buf = devm_kzalloc(dev, sizeof(*buf), GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	spm = of_parse_phandle(dev->of_node, "mediatek,spm", 0);
	if (!spm)
		return -EINVAL;
	ret = of_address_to_resource(spm, 0, &res);
	of_node_put(spm);
	if (ret)
		return ret;
	/* SPM owns the bank; this clock owns only RF_CK_BUF's atomic SET/CLR
	 * audio bits. Avoid generic syscon clock/reset acquisition on SCPSYS.
	 */
	buf->base = devm_ioremap(dev, res.start + 0x620, 12);
	if (!buf->base)
		return -ENOMEM;
	buf->hw.init = &init;
	ret = devm_clk_hw_register(dev, &buf->hw);
	if (ret)
		return ret;
	return devm_of_clk_add_hw_provider(dev, of_clk_hw_simple_get, &buf->hw);
}

static const struct of_device_id mt6580_audio_buffer_match[] = {
	{ .compatible = "mediatek,mt6580-audio-clock-buffer" },
	{}
};
MODULE_DEVICE_TABLE(of, mt6580_audio_buffer_match);

static struct platform_driver mt6580_audio_buffer_driver = {
	.probe = mt6580_audio_buffer_probe,
	.driver = {
		.name = "mt6580-audio-buffer",
		.of_match_table = mt6580_audio_buffer_match,
	},
};
module_platform_driver(mt6580_audio_buffer_driver);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("MT6580 RF audio clock buffer");
