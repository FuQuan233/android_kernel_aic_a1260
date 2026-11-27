// SPDX-License-Identifier: GPL-2.0
/* MT6572/MT6580 runtime clock gating; genpd controls MFG. */
#include <linux/platform_device.h>
#include <linux/clk.h>
#include <linux/mfd/syscon.h>
#include <linux/of.h>
#include <linux/pm_runtime.h>
#include <linux/dma-mapping.h>
#include <linux/regmap.h>

#include "platform_pmm.h"

#define MT6572_MFG_CG_SET	0x4
#define MT6572_MFG_CG_CLR	0x8
#define MT6572_MFG_BG3D		BIT(0)

static struct clk_bulk_data *mali_clocks;
static int mali_num_clocks;
static struct regmap *mt6572_mfgcfg;

static int mali_platform_clocks_enable(void)
{
	int ret;

	ret = clk_bulk_prepare_enable(mali_num_clocks, mali_clocks);
	if (ret)
		return ret;
	if (mt6572_mfgcfg) {
		ret = regmap_write(mt6572_mfgcfg, MT6572_MFG_CG_CLR, MT6572_MFG_BG3D);
		if (ret)
			clk_bulk_disable_unprepare(mali_num_clocks, mali_clocks);
	}
	return ret;
}

static void mali_platform_clocks_disable(void)
{
	if (mt6572_mfgcfg)
		regmap_write(mt6572_mfgcfg, MT6572_MFG_CG_SET, MT6572_MFG_BG3D);
	clk_bulk_disable_unprepare(mali_num_clocks, mali_clocks);
}

int mali_platform_device_init(struct platform_device *pdev)
{
	int ret;

	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	mali_num_clocks = devm_clk_bulk_get_all(&pdev->dev, &mali_clocks);
	if (mali_num_clocks < 0)
		return mali_num_clocks;

	mt6572_mfgcfg = NULL;
	if (of_device_is_compatible(pdev->dev.of_node, "mediatek,mt6572-mali")) {
		struct regmap *map;

		map = syscon_regmap_lookup_by_phandle(pdev->dev.of_node, "mediatek,mfgcfg");
		if (IS_ERR(map))
			return PTR_ERR(map);
		if (!mali_num_clocks || clk_get_rate(mali_clocks[0].clk) != 416000000)
			return dev_err_probe(&pdev->dev, -EINVAL, "Expected LK 416 MHz MFG clock\n");
		mt6572_mfgcfg = map;
	}
	ret = mali_platform_clocks_enable();
	if (ret)
		return ret;

	ret = pm_runtime_set_active(&pdev->dev);
	if (ret) {
		mali_platform_clocks_disable();
		return ret;
	}
	pm_runtime_set_autosuspend_delay(&pdev->dev, 100);
	pm_runtime_use_autosuspend(&pdev->dev);
	pm_runtime_enable(&pdev->dev);
	mali_platform_devfreq_prepare();
	/* Keep initialization powered until the DDK has registered all groups. */
	pm_runtime_get_noresume(&pdev->dev);
	dev_info(&pdev->dev,
		 "Utgard r8p0: runtime MFG gating, shared VPROC retained\n");
	return 0;
}

int mali_platform_device_deinit(struct platform_device *pdev)
{
	mali_platform_devfreq_unprepare();
	pm_runtime_put_noidle(&pdev->dev);
	pm_runtime_disable(&pdev->dev);
	mali_platform_clocks_disable();
	return 0;
}

int mali_platform_runtime_resume(void)
{
	int ret = mali_platform_clocks_enable();

	if (ret)
		return ret;
	ret = mali_platform_devfreq_resume();
	if (ret)
		mali_platform_clocks_disable();
	return ret;
}

int mali_platform_runtime_suspend(void)
{
	int ret = mali_platform_devfreq_suspend();

	if (ret)
		return ret;
	mali_platform_clocks_disable();
	return 0;
}
