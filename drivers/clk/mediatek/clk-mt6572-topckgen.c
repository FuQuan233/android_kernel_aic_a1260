// SPDX-License-Identifier: GPL-2.0-only
#include <linux/clk-provider.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/spinlock.h>

#include <dt-bindings/clock/mediatek,mt6572-clk.h>

#include "clk-gate.h"
#include "clk-mtk.h"

static const struct mtk_gate_regs mt6572_top0_regs = {
	.sta_ofs = 0x20,
	.set_ofs = 0x50,
	.clr_ofs = 0x80,
};

static const struct mtk_gate_regs mt6572_top1_regs = {
	.sta_ofs = 0x24,
	.set_ofs = 0x54,
	.clr_ofs = 0x84,
};

/* The bus parent is the firmware-selected AXI clock. */
static const struct mtk_gate mt6572_top_gates[] = {
	GATE_MTK(CLK_TOP_MFG_MM, "mt6572_mfg_mm", "mt6572_univpll_d3",
		  &mt6572_top0_regs, 2, &mtk_clk_gate_ops_setclr),
	GATE_MTK(CLK_TOP_APDMA, "mt6572_apdma", "mt6572_axi",
		  &mt6572_top1_regs, 2, &mtk_clk_gate_ops_setclr),
	GATE_MTK(CLK_TOP_I2C0, "mt6572_i2c0", "mt6572_axi",
		  &mt6572_top1_regs, 3, &mtk_clk_gate_ops_setclr),
	GATE_MTK(CLK_TOP_I2C1, "mt6572_i2c1", "mt6572_axi",
		  &mt6572_top1_regs, 4, &mtk_clk_gate_ops_setclr),
	GATE_MTK(CLK_TOP_PWM, "mt6572_pwm", "mt6572_axi",
		  &mt6572_top1_regs, 9, &mtk_clk_gate_ops_setclr),
	GATE_MTK(CLK_TOP_USB, "mt6572_usb", NULL, &mt6572_top1_regs,
		  13, &mtk_clk_gate_ops_setclr),
	GATE_MTK(CLK_TOP_MSDC0, "mt6572_msdc0", "mt6572_msdc0_sel",
		  &mt6572_top1_regs, 17, &mtk_clk_gate_ops_setclr),
	GATE_MTK(CLK_TOP_BTIF, "mt6572_btif", "mt6572_axi",
		  &mt6572_top1_regs, 12, &mtk_clk_gate_ops_setclr),
	/* SPM must keep running after the last connectivity user leaves. */
	GATE_MTK_FLAGS(CLK_TOP_SPM, "mt6572_spm", "dummy26m", &mt6572_top1_regs,
		       26, &mtk_clk_gate_ops_setclr, CLK_IS_CRITICAL),
	GATE_MTK(CLK_TOP_AUDIO, "mt6572_audio", "mt6572_axi",
		  &mt6572_top1_regs, 25, &mtk_clk_gate_ops_setclr),
	GATE_MTK(CLK_TOP_MEMSLP_DLYER, "mt6572_memslp_dlyer", NULL,
		  &mt6572_top1_regs, 22, &mtk_clk_gate_ops_setclr),
};

static DEFINE_SPINLOCK(mt6572_mux_lock);
static const u32 mt6572_msdc0_parent_table[] = { 6, 7 };

static void mt6572_unregister_gates(void *data)
{
	mtk_clk_unregister_gates(mt6572_top_gates, ARRAY_SIZE(mt6572_top_gates),
				 data);
}

static int mt6572_topckgen_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct clk_hw_onecell_data *clks;
	struct clk_parent_data msdc0_parents[] = {
		{ .fw_name = "clk26m" },
		{ }
	};
	struct clk_hw *ref;
	void __iomem *base;
	int ret;

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);

	clks = mtk_devm_alloc_clk_data(dev, CLK_TOP_MEMSLP_DLYER + 1);
	if (!clks)
		return -ENOMEM;

	ref = devm_clk_hw_register_fixed_factor_fwname(dev, dev->of_node,
						      "mt6572_usb_48m", "univpll",
						      0, 1, 26);
	if (IS_ERR(ref))
		return PTR_ERR(ref);
	clks->hws[CLK_TOP_UNIV_48M_SEL] = ref;

	/* LK selects the fixed UNIVPLL / 3 MFG path (CLK_CFG_0[31] = 0). */
	if (!(readl(base) & BIT(31))) {
		ref = devm_clk_hw_register_fixed_factor_fwname(dev, dev->of_node,
							      "mt6572_univpll_d3", "univpll",
							      0, 1, 3);
		if (IS_ERR(ref))
			return PTR_ERR(ref);
	}

	ref = devm_clk_hw_register_fixed_factor_fwname(
		dev, dev->of_node, "mt6572_univpll_d6", "univpll", 0, 1, 6);
	if (IS_ERR(ref))
		return PTR_ERR(ref);
	msdc0_parents[1].hw = ref;
	clks->hws[CLK_TOP_UNIVPLL_D6] = ref;

	if (of_property_match_string(dev->of_node, "clock-names", "axi") >= 0) {
		ref = devm_clk_hw_register_fixed_factor_fwname(dev, dev->of_node,
							      "mt6572_axi", "axi", 0, 1, 1);
		if (IS_ERR(ref))
			return PTR_ERR(ref);
	}

	/* The oscillator and UNIVPLL paths do not depend on the DRAM PLL rate. */
	ref = devm_clk_hw_register_mux_parent_data_table(dev, "mt6572_msdc0_sel",
		msdc0_parents, ARRAY_SIZE(msdc0_parents), CLK_SET_RATE_NO_REPARENT,
		base, 11, 3, 0, mt6572_msdc0_parent_table, &mt6572_mux_lock);
	if (IS_ERR(ref))
		return PTR_ERR(ref);
	clks->hws[CLK_TOP_MSDC0_SEL] = ref;

	ret = mtk_clk_register_gates(dev, dev->of_node, mt6572_top_gates,
				     ARRAY_SIZE(mt6572_top_gates), clks);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, mt6572_unregister_gates, clks);
	if (ret)
		return ret;

	return devm_of_clk_add_hw_provider(dev, of_clk_hw_onecell_get, clks);
}

static const struct of_device_id mt6572_topckgen_of_match[] = {
	{ .compatible = "mediatek,mt6572-topckgen" },
	{}
};
MODULE_DEVICE_TABLE(of, mt6572_topckgen_of_match);

static struct platform_driver mt6572_topckgen_driver = {
	.probe = mt6572_topckgen_probe,
	.driver = {
		.name = "mt6572-topckgen",
		.of_match_table = mt6572_topckgen_of_match,
	},
};
module_platform_driver(mt6572_topckgen_driver);

MODULE_DESCRIPTION("MediaTek MT6572 TOPCKGEN clocks");
MODULE_LICENSE("GPL");
