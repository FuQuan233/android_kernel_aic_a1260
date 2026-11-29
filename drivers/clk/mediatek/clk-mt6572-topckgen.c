// SPDX-License-Identifier: GPL-2.0-only
#include <linux/clk-provider.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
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
	GATE_MTK(CLK_TOP_THERM, "mt6572_therm", "mt6572_axi",
		  &mt6572_top1_regs, 1, &mtk_clk_gate_ops_setclr),
	GATE_MTK(CLK_TOP_AUXADC, "mt6572_auxadc", "dummy26m",
		  &mt6572_top1_regs, 30, &mtk_clk_gate_ops_setclr),
};

static DEFINE_SPINLOCK(mt6572_mux_lock);
static const u32 mt6572_msdc0_parent_table[] = { 6, 7 };

#define MT6572_CPU_MUX		0x000
#define MT6572_CPU_DIV		0x008
#define MT6572_CPU_MUX_MASK	GENMASK(3, 2)
#define MT6572_CPU_ARMPLL	BIT(2)
#define MT6572_CPU_MAINPLL	GENMASK(3, 2)
#define MT6572_ARMPLL_PCW	0x104
#define MT6572_MAINPLL_PCW	0x124
#define MT6572_PLL_FIELDS	(GENMASK(26, 24) | GENMASK(20, 0))
#define MT6572_PLL_CHANGE	BIT(31)
#define MT6572_MPLL_DIV_EN	0x030
#define MT6572_MPLL_DIV_SET	0x060
#define MT6572_MPLL_DIV_CLR	0x090
#define MT6572_MPLL_D2		BIT(0)

struct mt6572_cpu_clk {
	struct clk_hw hw;
	void __iomem *infracfg;
	void __iomem *apmixedsys;
	void __iomem *topckgen;
};

static const struct {
	unsigned long rate;
	u32 pcw;
} mt6572_cpu_rates[] = {
	{ 598000000, 0x010b8000 },
	{ 806000000, 0x010f8000 },
	{ 1001000000, 0x0009a000 },
};

static unsigned long mt6572_pll_rate(u32 pcw, unsigned long parent_rate)
{
	u64 rate = (u64)(pcw & GENMASK(20, 0)) * parent_rate;

	return rate >> (14 + ((pcw >> 24) & 7));
}

static unsigned long mt6572_cpu_recalc_rate(struct clk_hw *hw, unsigned long parent_rate)
{
	struct mt6572_cpu_clk *cpu = container_of(hw, struct mt6572_cpu_clk, hw);
	u32 mux = readl(cpu->infracfg + MT6572_CPU_MUX) & MT6572_CPU_MUX_MASK;

	if (mux == MT6572_CPU_ARMPLL)
		return mt6572_pll_rate(readl(cpu->apmixedsys + MT6572_ARMPLL_PCW), parent_rate);
	if (mux == MT6572_CPU_MAINPLL)
		return mt6572_pll_rate(readl(cpu->apmixedsys + MT6572_MAINPLL_PCW),
				       parent_rate) / 2;
	return mux ? 0 : parent_rate;
}

static long mt6572_cpu_round_rate(struct clk_hw *hw, unsigned long rate,
				  unsigned long *parent_rate)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(mt6572_cpu_rates) - 1; i++)
		if (rate <= mt6572_cpu_rates[i].rate)
			break;
	return mt6572_cpu_rates[i].rate;
}

static int mt6572_cpu_set_rate(struct clk_hw *hw, unsigned long rate,
			      unsigned long parent_rate)
{
	struct mt6572_cpu_clk *cpu = container_of(hw, struct mt6572_cpu_clk, hw);
	unsigned long flags;
	bool gate_was_on;
	int ret = 0;
	u32 mux, old, target;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(mt6572_cpu_rates); i++)
		if (mt6572_cpu_rates[i].rate == rate)
			break;
	if (i == ARRAY_SIZE(mt6572_cpu_rates))
		return -EINVAL;

	spin_lock_irqsave(&mt6572_mux_lock, flags);
	mux = readl(cpu->infracfg + MT6572_CPU_MUX);
	if ((mux & MT6572_CPU_MUX_MASK) != MT6572_CPU_ARMPLL ||
	    (readl(cpu->infracfg + MT6572_CPU_DIV) & GENMASK(4, 0))) {
		ret = -EBUSY;
		goto unlock;
	}

	old = readl(cpu->apmixedsys + MT6572_ARMPLL_PCW);
	target = mt6572_cpu_rates[i].pcw;
	if ((old & MT6572_PLL_FIELDS) == target)
		goto unlock;

	/* The BSP uses MAINPLL / 2 while reprogramming the cluster PLL. */
	gate_was_on = readl(cpu->topckgen + MT6572_MPLL_DIV_EN) & MT6572_MPLL_D2;
	writel(MT6572_MPLL_D2, cpu->topckgen + MT6572_MPLL_DIV_SET);
	if (!(readl(cpu->topckgen + MT6572_MPLL_DIV_EN) & MT6572_MPLL_D2)) {
		ret = -EIO;
		goto unlock;
	}
	writel((mux & ~MT6572_CPU_MUX_MASK) | MT6572_CPU_MAINPLL,
	       cpu->infracfg + MT6572_CPU_MUX);
	if ((readl(cpu->infracfg + MT6572_CPU_MUX) & MT6572_CPU_MUX_MASK) != MT6572_CPU_MAINPLL) {
		ret = -EIO;
		goto restore_mux;
	}

	writel((old & ~MT6572_PLL_FIELDS) | target | MT6572_PLL_CHANGE,
	       cpu->apmixedsys + MT6572_ARMPLL_PCW);
	udelay(30);
	if ((readl(cpu->apmixedsys + MT6572_ARMPLL_PCW) & MT6572_PLL_FIELDS) != target) {
		writel(old | MT6572_PLL_CHANGE, cpu->apmixedsys + MT6572_ARMPLL_PCW);
		udelay(30);
		ret = -EIO;
	}

restore_mux:
	writel(mux, cpu->infracfg + MT6572_CPU_MUX);
	if ((readl(cpu->infracfg + MT6572_CPU_MUX) & MT6572_CPU_MUX_MASK) != MT6572_CPU_ARMPLL)
		ret = -EIO;
	else if (!gate_was_on)
		writel(MT6572_MPLL_D2, cpu->topckgen + MT6572_MPLL_DIV_CLR);
unlock:
	spin_unlock_irqrestore(&mt6572_mux_lock, flags);
	return ret;
}

static const struct clk_ops mt6572_cpu_ops = {
	.recalc_rate = mt6572_cpu_recalc_rate,
	.round_rate = mt6572_cpu_round_rate,
	.set_rate = mt6572_cpu_set_rate,
};

static void __iomem *mt6572_iomap_syscon(struct device *dev, const char *name)
{
	struct device_node *node;
	struct resource res;
	int ret;

	node = of_parse_phandle(dev->of_node, name, 0);
	if (!node)
		return NULL;
	ret = of_address_to_resource(node, 0, &res);
	of_node_put(node);
	if (ret)
		return NULL;
	return devm_ioremap(dev, res.start, resource_size(&res));
}

static int mt6572_register_cpu_clk(struct device *dev, void __iomem *base,
				  struct clk_hw_onecell_data *clks)
{
	const struct clk_parent_data parent = { .fw_name = "clk26m" };
	const struct clk_init_data init = {
		.name = "mt6572_cpu",
		.ops = &mt6572_cpu_ops,
		.parent_data = &parent,
		.num_parents = 1,
		.flags = CLK_GET_RATE_NOCACHE,
	};
	struct mt6572_cpu_clk *cpu;
	int ret;

	if (!of_property_present(dev->of_node, "mediatek,apmixedsys"))
		return 0;

	cpu = devm_kzalloc(dev, sizeof(*cpu), GFP_KERNEL);
	if (!cpu)
		return -ENOMEM;
	cpu->topckgen = base;
	cpu->apmixedsys = mt6572_iomap_syscon(dev, "mediatek,apmixedsys");
	cpu->infracfg = mt6572_iomap_syscon(dev, "mediatek,infracfg");
	if (!cpu->apmixedsys || !cpu->infracfg)
		return -EINVAL;

	cpu->hw.init = &init;
	ret = devm_clk_hw_register(dev, &cpu->hw);
	if (!ret)
		clks->hws[CLK_TOP_CPU] = &cpu->hw;
	return ret;
}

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

	clks = mtk_devm_alloc_clk_data(dev, CLK_TOP_CPU + 1);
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

	ret = mt6572_register_cpu_clk(dev, base, clks);
	if (ret)
		return ret;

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
