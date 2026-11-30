// SPDX-License-Identifier: GPL-2.0-only
#include <linux/clk-provider.h>
#include <linux/module.h>
#include <linux/platform_device.h>

#include <dt-bindings/clock/mediatek,mt6572-clk.h>

#include "clk-gate.h"
#include "clk-mtk.h"

static const struct mtk_gate_regs mt6572_mm_regs = {
	.sta_ofs = 0x100,
	.set_ofs = 0x104,
	.clr_ofs = 0x108,
};

static const struct mtk_gate mt6572_mm_gates[] = {
	/* Keep the LK scanout running until the display driver takes over. */
	GATE_MTK_FLAGS(CLK_MM_SMI_COMMON, "mt6572_smi_common", NULL,
		       &mt6572_mm_regs, 0, &mtk_clk_gate_ops_setclr, CLK_IGNORE_UNUSED),
	GATE_MTK_FLAGS(CLK_MM_SMI_LARB0, "mt6572_smi_larb0", "mt6572_smi_common",
		       &mt6572_mm_regs, 1, &mtk_clk_gate_ops_setclr, CLK_IGNORE_UNUSED),
	GATE_MTK(CLK_MM_VCODEC, "mt6572_vcodec", "mt6572_smi_larb0", &mt6572_mm_regs,
		 19, &mtk_clk_gate_ops_setclr),
};

static const struct mtk_clk_desc mt6572_mm_desc = {
	.clks = mt6572_mm_gates,
	.num_clks = ARRAY_SIZE(mt6572_mm_gates),
};

static const struct of_device_id mt6572_mm_of_match[] = {
	{ .compatible = "mediatek,mt6572-mm-clock", .data = &mt6572_mm_desc },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6572_mm_of_match);

static struct platform_driver mt6572_mm_driver = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt6572-mm",
		.of_match_table = mt6572_mm_of_match,
	},
};
module_platform_driver(mt6572_mm_driver);

MODULE_DESCRIPTION("MediaTek MT6572 multimedia clocks");
MODULE_LICENSE("GPL");
