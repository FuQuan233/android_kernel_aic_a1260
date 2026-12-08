// SPDX-License-Identifier: GPL-2.0-only
/*
 * Panel control and scanout for a display pipeline initialized by LK.
 * LK provides the video timing and D-PHY setup.
 */

#include <linux/backlight.h>
#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/mfd/syscon.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/of_reserved_mem.h>
#include <linux/overflow.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/regmap.h>
#include <linux/spinlock.h>
#include <linux/suspend.h>
#include <linux/timekeeping.h>
#include <trace/events/power.h>

#include <drm/drm_crtc.h>
#include <drm/drm_device.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_panel.h>
#include <drm/drm_vblank.h>

#include "mt6572-lk-dsi.h"

#define DSI_START		0x000
#define DSI_INTEN		0x008
#define DSI_INTSTA		0x00c
#define DSI_BUSY		BIT(31)
#define DSI_VM_DONE		BIT(3)
#define DSI_CMD_DONE		BIT(1)
#define DSI_CON_CTRL		0x010
#define DSI_RESET		BIT(0)
#define DSI_MODE_CTRL		0x014
#define DSI_MODE_MASK		GENMASK(1, 0)
#define DSI_VACT_NL		0x02c
#define DSI_VACT_LINES		GENMASK(11, 0)
#define DSI_CMDQ_SIZE		0x060
#define DSI_PHY_LCCON		0x104
#define DSI_LC_HS_TX_EN		BIT(0)
#define DSI_CMDQ		0x180
#define DSI_CMDQ_LONG_PACKET	BIT(1)
#define DSI_MAX_PAYLOAD		32

#define OVL_ENABLE		0x00c
#define OVL_ROI_SIZE		0x020
#define OVL_ROI_WIDTH		GENMASK(11, 0)
#define OVL_ROI_HEIGHT		GENMASK(27, 16)
#define OVL_SRC_CON		0x02c
#define OVL_SRC_LAYERS		GENMASK(3, 0)
#define OVL_LAYER_LOGO		BIT(2)
#define OVL_LAYER_SCANOUT	BIT(3)
#define OVL_L2_CON		0x070
#define OVL_L3_CON		0x090
#define OVL_L3_SRCKEY_EN	BIT(30)
#define OVL_L3_RGB_SWAP		BIT(25)
#define OVL_L3_BYTE_SWAP	BIT(24)
#define OVL_L3_FORMAT		GENMASK(15, 12)
#define OVL_FORMAT_XRGB8888	4
#define OVL_L3_ALPHA_EN		BIT(8)
#define OVL_L3_SRC_SIZE		0x098
#define OVL_L3_OFFSET		0x09c
#define OVL_L3_ADDR		0x0a0
#define OVL_L3_PITCH		0x0a4
#define OVL_L3_SRC_PITCH	GENMASK(15, 0)
#define OVL_RDMA2_CTRL		0x100
#define OVL_RDMA3_CTRL		0x120

#define RDMA_INT_ENABLE		0x000
#define RDMA_INT_STATUS		0x004
#define RDMA_FRAME_START	BIT(1)
#define RDMA_GLOBAL_CON		0x010
#define RDMA_ENGINE_EN		BIT(0)
#define RDMA_MEMORY_MODE	BIT(1)
#define RDMA_SIZE_CON0		0x014
#define RDMA_WIDTH		GENMASK(11, 0)
#define RDMA_SIZE_CON1		0x018
#define RDMA_HEIGHT		GENMASK(19, 0)

#define DISP_MUTEX_COMMIT	0x00c
#define DISP_MUTEX_OVL		BIT(3)
#define DISP_MUTEX_RDMA		BIT(10)
#define DISP_MUTEX0_EN		0x020
#define DISP_MUTEX0_LOCK	0x024
#define DISP_MUTEX_REQUEST	BIT(0)
#define DISP_MUTEX_ACQUIRED	BIT(1)
#define DISP_MUTEX0_MOD		0x02c
#define DISP_MUTEX0_SOF		0x030
#define DISP_MUTEX_SOF_DSI	1
#define FLIP_TIMEOUT_MS		75
#define FRAME_PERIOD_SAMPLES	5

#define MMSYS_CG0		0x100
#define MMSYS_CG1		0x110
/* Bits 0, 1 and 19 in CG0 belong to the Linux clock provider. */
#define MMSYS_CG0_FIRMWARE	(GENMASK(21, 2) & ~BIT(19))
#define MMSYS_CG1_FIRMWARE	GENMASK(6, 0)

#define MIPITX_LDO		0x000
#define MIPITX_LDO_EN		GENMASK(1, 0)
#define MIPITX_CLOCK_LANE	0x004
#define MIPITX_DATA_LANE0	0x008
#define MIPITX_LANE_LDO_EN	BIT(0)
#define MIPITX_TOP		0x040
#define MIPITX_HS_BIAS_EN	BIT(1)
#define MIPITX_PAD_TIE_LOW	BIT(11)
#define MIPITX_BANDGAP		0x044
#define MIPITX_BANDGAP_EN	GENMASK(1, 0)
#define MIPITX_PLL		0x050
#define MIPITX_PLL_EN		BIT(0)
#define MIPITX_PLL_POWER		0x068
#define MIPITX_PLL_POWER_ON	BIT(0)
#define MIPITX_PLL_ISOLATE	BIT(1)
#define MIPITX_PLL_POWER_ACK	BIT(8)

/* Writable configuration for the LK OVL -> RDMA -> COLOR -> BLS -> DSI path. */
static const u16 mt6572_mmsys_offsets[] = {
	0x020, 0x030, 0x04c, 0x050, 0x054, 0x058, 0x120, 0x12c,
};
static const u16 mt6572_ovl_offsets[] = {
	0x004, OVL_ROI_SIZE, 0x024, 0x028,
	OVL_L2_CON, 0x074, 0x078, 0x07c, 0x080, 0x084,
	OVL_L3_CON, 0x094, OVL_L3_SRC_SIZE, OVL_L3_OFFSET, OVL_L3_ADDR, OVL_L3_PITCH,
	0x108, 0x10c, 0x110, 0x128, 0x12c, 0x130,
};
static const u16 mt6572_rdma_offsets[] = {
	0x000, RDMA_SIZE_CON0, RDMA_SIZE_CON1, 0x01c, 0x024, 0x02c, 0x030,
	0x034, 0x038, 0x040,
};
static const u16 mt6572_color_offsets[] = {
	0x400, 0xf50, 0xf54, 0xf00, /* Configuration, size, start */
};
static const u16 mt6572_bls_offsets[] = {
	0x018, 0x0a0, 0x0a8, 0x000, /* Source size, PWM, enable */
};
static const u16 mt6572_mutex_offsets[] = {
	0x000, DISP_MUTEX0_MOD, DISP_MUTEX0_SOF,
};
static const u16 mt6572_dsi_offsets[] = {
	DSI_CON_CTRL, 0x018, 0x01c, 0x020, 0x024, 0x028, DSI_VACT_NL,
	0x050, 0x054, 0x058, 0x05c, 0x064, 0x090, 0x108,
	0x110, 0x114, 0x118, 0x11c, 0x120, 0x130,
};
static const u16 mt6572_mipitx_offsets[] = {
	MIPITX_BANDGAP, MIPITX_LDO, MIPITX_PLL_POWER, MIPITX_CLOCK_LANE,
	MIPITX_DATA_LANE0, MIPITX_PLL, MIPITX_TOP,
};

struct mt6572_lk_dsi_context {
	u32 mmsys[ARRAY_SIZE(mt6572_mmsys_offsets)];
	u32 ovl[ARRAY_SIZE(mt6572_ovl_offsets)];
	u32 rdma[ARRAY_SIZE(mt6572_rdma_offsets)];
	u32 color[ARRAY_SIZE(mt6572_color_offsets)];
	u32 bls[ARRAY_SIZE(mt6572_bls_offsets)];
	u32 mutex[ARRAY_SIZE(mt6572_mutex_offsets)];
	u32 dsi[ARRAY_SIZE(mt6572_dsi_offsets)];
	u32 mipitx[ARRAY_SIZE(mt6572_mipitx_offsets)];
	u32 cg0, cg1;
	u32 mode, start, inten, clock;
	u32 ovl_enable, ovl_sources, ovl_logo_rdma, ovl_rdma, rdma_enable, mutex_enable;
};

struct mt6572_lk_dsi {
	struct mipi_dsi_host host;
	void __iomem *regs;
	void __iomem *ovl;
	void __iomem *mutex;
	void __iomem *rdma;
	void __iomem *color;
	void __iomem *bls;
	void __iomem *mipitx;
	struct regmap *mmsys;
	struct clk *smi;
	struct drm_panel *panel;
	struct mt6572_lk_dsi_context context;
	resource_size_t scanout;
	struct mutex flip_lock;
	spinlock_t irq_lock;
	struct completion flip_done;
	struct completion period_done;
	struct drm_crtc *crtc;
	size_t buffer_stride;
	u32 scanout_con;
	u32 scanout_pitch;
	u64 first_frame_ns;
	u32 period_ns;
	unsigned int period_samples;
	unsigned int front;
	int irq;
	bool flip_pending;
	bool vblank_enabled;
	bool scanout_running;
	ktime_t suspend_boot_offset;
	bool command_mode;
	bool video_ready;
	bool suspended;
	bool charger_boot;
};

void mt6572_lk_scanout_charger_backlight(struct mt6572_lk_dsi *dsi, bool enable)
{
	struct backlight_device *backlight;

	if (!IS_REACHABLE(CONFIG_BACKLIGHT_CLASS_DEVICE) ||
	    !dsi->charger_boot || !dsi->panel || !dsi->panel->backlight)
		return;

	backlight = dsi->panel->backlight;
	if (enable) {
		if (!backlight->props.brightness)
			backlight_device_set_brightness(backlight,
				DIV_ROUND_UP(backlight->props.max_brightness, 4));
		backlight_enable(backlight);
	} else {
		backlight_disable(backlight);
	}
}
EXPORT_SYMBOL_GPL(mt6572_lk_scanout_charger_backlight);

static void mt6572_lk_update_irq(struct mt6572_lk_dsi *dsi)
{
	if (dsi->scanout_running)
		writel(dsi->flip_pending || dsi->vblank_enabled || dsi->period_samples ?
		       RDMA_FRAME_START : 0,
		       dsi->rdma + RDMA_INT_ENABLE);
}

static irqreturn_t mt6572_lk_frame_irq(int irq, void *data)
{
	struct mt6572_lk_dsi *dsi = data;
	struct drm_crtc *crtc;
	bool flipped = false;

	spin_lock(&dsi->irq_lock);
	if (!dsi->scanout_running ||
	    !(readl(dsi->rdma + RDMA_INT_STATUS) & RDMA_FRAME_START)) {
		spin_unlock(&dsi->irq_lock);
		return IRQ_NONE;
	}

	writel((u32)~RDMA_FRAME_START, dsi->rdma + RDMA_INT_STATUS);
	crtc = dsi->crtc;
	if (dsi->period_samples == FRAME_PERIOD_SAMPLES)
		dsi->first_frame_ns = ktime_get_ns();
	if (dsi->period_samples && !--dsi->period_samples) {
		dsi->period_ns = div_u64(ktime_get_ns() - dsi->first_frame_ns,
					 FRAME_PERIOD_SAMPLES - 1);
		mt6572_lk_update_irq(dsi);
		complete(&dsi->period_done);
	}

	if (dsi->flip_pending &&
	    !(readl(dsi->mutex + DISP_MUTEX0_LOCK) & DISP_MUTEX_ACQUIRED) &&
	    !(readl(dsi->mutex + DISP_MUTEX_COMMIT) & DISP_MUTEX_OVL)) {
		dsi->front ^= 1;
		dsi->flip_pending = false;
		mt6572_lk_update_irq(dsi);
		flipped = true;
	}
	spin_unlock(&dsi->irq_lock);

	drm_crtc_handle_vblank(crtc);
	if (flipped)
		complete_all(&dsi->flip_done);
	return IRQ_HANDLED;
}

struct mt6572_lk_dsi *mt6572_lk_scanout_get(struct device *dev)
{
	struct device_node *node __free(device_node) = of_parse_phandle(dev->of_node, "display", 0);
	struct platform_device *pdev;
	struct mt6572_lk_dsi *dsi;

	if (!of_device_is_compatible(node, "mediatek,mt6572-dsi-lk"))
		return NULL;

	pdev = of_find_device_by_node(node);
	if (!pdev)
		return ERR_PTR(-EPROBE_DEFER);

	if (device_link_add(dev, &pdev->dev, DL_FLAG_AUTOREMOVE_CONSUMER))
		dsi = platform_get_drvdata(pdev);
	else
		dsi = NULL;
	put_device(&pdev->dev);

	if (!dsi || !READ_ONCE(dsi->video_ready))
		return ERR_PTR(-EPROBE_DEFER);
	return dsi;
}
EXPORT_SYMBOL_GPL(mt6572_lk_scanout_get);

static void mt6572_lk_scanout_stop(struct mt6572_lk_dsi *dsi)
{
	unsigned long flags;

	spin_lock_irqsave(&dsi->irq_lock, flags);
	if (dsi->scanout_running) {
		writel(0, dsi->rdma + RDMA_INT_ENABLE);
		readl(dsi->rdma + RDMA_INT_ENABLE);
		dsi->scanout_running = false;
	}
	spin_unlock_irqrestore(&dsi->irq_lock, flags);
	synchronize_irq(dsi->irq);
}

static void mt6572_lk_scanout_start(struct mt6572_lk_dsi *dsi)
{
	unsigned long flags;

	spin_lock_irqsave(&dsi->irq_lock, flags);
	writel(0, dsi->rdma + RDMA_INT_STATUS);
	dsi->scanout_running = true;
	mt6572_lk_update_irq(dsi);
	spin_unlock_irqrestore(&dsi->irq_lock, flags);
}

static void mt6572_lk_scanout_release(void *data)
{
	struct mt6572_lk_dsi *dsi = data;

	mutex_lock(&dsi->flip_lock);
	mt6572_lk_scanout_stop(dsi);
	dsi->crtc = NULL;
	dsi->vblank_enabled = false;
	dsi->flip_pending = false;
	complete_all(&dsi->flip_done);
	mutex_unlock(&dsi->flip_lock);
}

int mt6572_lk_scanout_init(struct mt6572_lk_dsi *dsi, struct drm_crtc *crtc,
			   const struct resource *mem, unsigned int pitch, unsigned int height,
			   u32 *period_ns, bool *logo_active)
{
	size_t buffer_size, stride;
	resource_size_t address;
	unsigned long flags;

	if (!pitch || !height || pitch > FIELD_MAX(OVL_L3_SRC_PITCH) ||
	    check_mul_overflow((size_t)pitch, (size_t)height, &buffer_size) ||
	    buffer_size > SIZE_MAX - (PAGE_SIZE - 1))
		return -EINVAL;

	stride = PAGE_ALIGN(buffer_size);
	if (dsi->irq <= 0 || mem->start != dsi->scanout ||
	    resource_size(mem) < stride || resource_size(mem) - stride < buffer_size ||
	    mem->end > U32_MAX)
		return -EINVAL;

	mutex_lock(&dsi->flip_lock);
	address = readl(dsi->ovl + OVL_L3_ADDR);
	if (dsi->crtc || (address != dsi->scanout && address != dsi->scanout + stride)) {
		mutex_unlock(&dsi->flip_lock);
		return -EBUSY;
	}

	dsi->front = address != dsi->scanout;
	*logo_active = !!(readl(dsi->ovl + OVL_SRC_CON) & OVL_LAYER_LOGO);
	dsi->buffer_stride = stride;
	dsi->scanout_con = readl(dsi->ovl + OVL_L3_CON);
	dsi->scanout_con &= ~(OVL_L3_FORMAT | OVL_L3_ALPHA_EN | OVL_L3_BYTE_SWAP |
			      OVL_L3_SRCKEY_EN);
	dsi->scanout_con |= FIELD_PREP(OVL_L3_FORMAT, OVL_FORMAT_XRGB8888) | OVL_L3_RGB_SWAP;
	dsi->scanout_pitch = readl(dsi->ovl + OVL_L3_PITCH);
	dsi->scanout_pitch = (dsi->scanout_pitch & ~OVL_L3_SRC_PITCH) |
			     FIELD_PREP(OVL_L3_SRC_PITCH, pitch);
	dsi->crtc = crtc;
	dsi->period_ns = 0;
	dsi->period_samples = FRAME_PERIOD_SAMPLES;
	reinit_completion(&dsi->period_done);
	mt6572_lk_scanout_start(dsi);
	if (!wait_for_completion_timeout(&dsi->period_done, msecs_to_jiffies(150))) {
		spin_lock_irqsave(&dsi->irq_lock, flags);
		dsi->period_samples = 0;
		mt6572_lk_update_irq(dsi);
		spin_unlock_irqrestore(&dsi->irq_lock, flags);
	}
	mutex_unlock(&dsi->flip_lock);

	*period_ns = dsi->period_ns;
	dev_info(dsi->host.dev,
		 "RDMA frame IRQ, period %u ns, two scanout buffers at %#llx, %#llx\n",
		 *period_ns, (u64)dsi->scanout, (u64)dsi->scanout + stride);
	return devm_add_action_or_reset(crtc->dev->dev, mt6572_lk_scanout_release, dsi);
}
EXPORT_SYMBOL_GPL(mt6572_lk_scanout_init);

int mt6572_lk_scanout_begin(struct mt6572_lk_dsi *dsi, size_t *offset)
{
	mutex_lock(&dsi->flip_lock);
	if (!dsi->scanout_running) {
		mutex_unlock(&dsi->flip_lock);
		return -EHOSTDOWN;
	}
	if (!wait_for_completion_timeout(&dsi->flip_done, msecs_to_jiffies(FLIP_TIMEOUT_MS))) {
		mutex_unlock(&dsi->flip_lock);
		return -ETIMEDOUT;
	}

	*offset = (dsi->front ^ 1) * dsi->buffer_stride;
	return 0;
}
EXPORT_SYMBOL_GPL(mt6572_lk_scanout_begin);

int mt6572_lk_scanout_end(struct mt6572_lk_dsi *dsi, bool flip)
{
	unsigned long flags;
	u32 status, sources;
	int ret = 0;

	if (!flip)
		goto unlock;

	writel(DISP_MUTEX_REQUEST, dsi->mutex + DISP_MUTEX0_LOCK);
	ret = readl_poll_timeout(dsi->mutex + DISP_MUTEX0_LOCK, status,
				 status & DISP_MUTEX_ACQUIRED, 10, 50000);
	if (ret) {
		writel(0, dsi->mutex + DISP_MUTEX0_LOCK);
		goto unlock;
	}

	reinit_completion(&dsi->flip_done);
	spin_lock_irqsave(&dsi->irq_lock, flags);
	/* Flush the write-combined back buffer before publishing its address. */
	wmb();
	/* Replace LK's format, colour key and logo together with the new frame. */
	writel(dsi->scanout_con, dsi->ovl + OVL_L3_CON);
	writel(dsi->scanout_pitch, dsi->ovl + OVL_L3_PITCH);
	writel(dsi->scanout + (dsi->front ^ 1) * dsi->buffer_stride, dsi->ovl + OVL_L3_ADDR);
	sources = readl(dsi->ovl + OVL_SRC_CON);
	if (sources & OVL_LAYER_LOGO)
		writel(sources & ~OVL_LAYER_LOGO, dsi->ovl + OVL_SRC_CON);
	dsi->flip_pending = true;
	writel((u32)~RDMA_FRAME_START, dsi->rdma + RDMA_INT_STATUS);
	writel(0, dsi->mutex + DISP_MUTEX0_LOCK);
	mt6572_lk_update_irq(dsi);
	spin_unlock_irqrestore(&dsi->irq_lock, flags);

	if (!wait_for_completion_timeout(&dsi->flip_done, msecs_to_jiffies(FLIP_TIMEOUT_MS)))
		ret = -ETIMEDOUT;
	else if (sources & OVL_LAYER_LOGO)
		dev_info(dsi->host.dev, "Replaced LK logo with the first DRM frame\n");

unlock:
	mutex_unlock(&dsi->flip_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(mt6572_lk_scanout_end);

void mt6572_lk_scanout_vblank(struct mt6572_lk_dsi *dsi, bool enable)
{
	unsigned long flags;

	spin_lock_irqsave(&dsi->irq_lock, flags);
	/* Do not deliver an old frame that arrived while the IRQ was masked. */
	if (enable && !dsi->flip_pending && dsi->scanout_running)
		writel((u32)~RDMA_FRAME_START, dsi->rdma + RDMA_INT_STATUS);
	dsi->vblank_enabled = enable;
	mt6572_lk_update_irq(dsi);
	spin_unlock_irqrestore(&dsi->irq_lock, flags);
}
EXPORT_SYMBOL_GPL(mt6572_lk_scanout_vblank);

static int mt6572_lk_dsi_stop_at_frame_end(void __iomem *regs, u32 mode)
{
	u32 status;

	writel(readl(regs + DSI_INTSTA) & ~DSI_VM_DONE, regs + DSI_INTSTA);
	writel(mode & ~DSI_MODE_MASK, regs + DSI_MODE_CTRL);
	return readl_poll_timeout(regs + DSI_INTSTA, status, status & DSI_VM_DONE,
				  10, 100000);
}

static void mt6572_lk_dsi_reset_host(void __iomem *regs)
{
	u32 control = readl(regs + DSI_CON_CTRL);

	writel(control | DSI_RESET, regs + DSI_CON_CTRL);
	readl(regs + DSI_CON_CTRL);
	writel(control & ~DSI_RESET, regs + DSI_CON_CTRL);
}

static int mt6572_lk_dsi_prepare_scanout(struct mt6572_lk_dsi *dsi)
{
	void __iomem *ovl = dsi->ovl;
	void __iomem *mutex = dsi->mutex;
	void __iomem *rdma = dsi->rdma;
	u32 sources, roi, status;
	u32 rdma_size = 0, height = 0;
	int ret;

	if (!ovl)
		return 0;

	sources = readl(ovl + OVL_SRC_CON);
	roi = readl(ovl + OVL_ROI_SIZE);
	if (readl(ovl + OVL_ENABLE) != 1 ||
	    (sources & (OVL_SRC_LAYERS & ~OVL_LAYER_LOGO)) != OVL_LAYER_SCANOUT ||
	    readl(ovl + OVL_L3_ADDR) != dsi->scanout ||
	    readl(ovl + OVL_L3_SRC_SIZE) != roi ||
	    readl(ovl + OVL_L3_OFFSET) ||
	    readl(mutex + DISP_MUTEX0_EN) != 1 ||
	    !(readl(mutex + DISP_MUTEX0_MOD) & DISP_MUTEX_OVL) ||
	    readl(mutex + DISP_MUTEX0_SOF) != DISP_MUTEX_SOF_DSI)
		return -ENODEV;

	/* LK leaves the direct-link RDMA height at zero on Z1. */
	if (rdma && (readl(mutex + DISP_MUTEX0_MOD) & DISP_MUTEX_RDMA) &&
	    (readl(rdma + RDMA_GLOBAL_CON) & (RDMA_ENGINE_EN | RDMA_MEMORY_MODE)) ==
		RDMA_ENGINE_EN &&
	    FIELD_GET(RDMA_WIDTH, readl(rdma + RDMA_SIZE_CON0)) ==
		FIELD_GET(OVL_ROI_WIDTH, roi)) {
		rdma_size = readl(rdma + RDMA_SIZE_CON1);
		if (!FIELD_GET(RDMA_HEIGHT, rdma_size) &&
		    FIELD_GET(OVL_ROI_HEIGHT, roi) ==
			FIELD_GET(DSI_VACT_LINES, readl(dsi->regs + DSI_VACT_NL)))
			height = FIELD_GET(OVL_ROI_HEIGHT, roi);
	}
	if (!height)
		return 0;
	if (readl(mutex + DISP_MUTEX0_LOCK))
		return -EBUSY;

	/* Fix the geometry while leaving LK's logo composition active. */
	writel(DISP_MUTEX_REQUEST, mutex + DISP_MUTEX0_LOCK);
	ret = readl_poll_timeout(mutex + DISP_MUTEX0_LOCK, status,
				 status & DISP_MUTEX_ACQUIRED, 10, 100000);
	if (!ret)
		writel((rdma_size & ~RDMA_HEIGHT) | FIELD_PREP(RDMA_HEIGHT, height),
		       rdma + RDMA_SIZE_CON1);
	writel(0, mutex + DISP_MUTEX0_LOCK);
	if (ret)
		return ret;

	ret = readl_poll_timeout(mutex + DISP_MUTEX0_LOCK, status,
				 !(status & DISP_MUTEX_ACQUIRED), 10, 100000);
	if (ret)
		return ret;

	ret = readl_poll_timeout(mutex + DISP_MUTEX_COMMIT, status,
				 !(status & DISP_MUTEX_RDMA), 10, 100000);
	if (!ret)
		dev_info(dsi->host.dev, "Initialized LK direct-link RDMA height to %u lines\n",
			 height);
	return ret;
}

static bool mt6572_lk_dsi_adopt_panel(struct mt6572_lk_dsi *dsi,
				     struct drm_panel *panel)
{
	bool adopted = false;

	if (!of_device_is_compatible(panel->dev->of_node, "jiabo,z1-st7785m") ||
	    !dsi->ovl || !dsi->rdma ||
	    !(readl(dsi->regs + DSI_PHY_LCCON) & DSI_LC_HS_TX_EN) ||
	    !(readl(dsi->ovl + OVL_SRC_CON) & OVL_LAYER_LOGO) ||
	    (readl(dsi->rdma + RDMA_GLOBAL_CON) & (RDMA_ENGINE_EN | RDMA_MEMORY_MODE)) !=
		RDMA_ENGINE_EN || mt6572_lk_dsi_prepare_scanout(dsi))
		return false;

	/* LK ran this panel's prepare sequence. There are no supply refs to take. */
	mutex_lock(&panel->follower_lock);
	if (list_empty(&panel->followers)) {
		panel->prepared = true;
		adopted = true;
	}
	mutex_unlock(&panel->follower_lock);
	return adopted;
}

static ssize_t mt6572_lk_dsi_transfer(struct mipi_dsi_host *host,
				      const struct mipi_dsi_msg *msg)
{
	struct mt6572_lk_dsi *dsi = container_of(host, struct mt6572_lk_dsi, host);
	void __iomem *regs = dsi->regs;
	struct mipi_dsi_packet packet;
	const u8 *payload = msg->tx_buf;
	unsigned int words = 1;
	u32 status, entry;
	int ret;

	if (!dsi->command_mode || msg->channel || msg->rx_len ||
	    msg->flags & MIPI_DSI_MSG_REQ_ACK || !(msg->flags & MIPI_DSI_MSG_USE_LPM))
		return -EOPNOTSUPP;
	if (msg->tx_len > DSI_MAX_PAYLOAD)
		return -EMSGSIZE;

	ret = mipi_dsi_create_packet(&packet, msg);
	if (ret)
		return ret;

	writel(0, regs + DSI_START);
	writel(readl(regs + DSI_INTSTA) & ~DSI_CMD_DONE, regs + DSI_INTSTA);
	entry = (u32)packet.header[0] << 8 | (u32)packet.header[1] << 16 |
		(u32)packet.header[2] << 24;
	if (packet.payload_length) {
		entry |= DSI_CMDQ_LONG_PACKET;
		for (size_t i = 0; i < packet.payload_length; i += 4) {
			u32 data = 0;

			for (size_t j = 0; j < 4 && i + j < packet.payload_length; j++)
				data |= (u32)payload[i + j] << (8 * j);
			writel(data, regs + DSI_CMDQ + words++ * 4);
		}
	}

	writel(entry, regs + DSI_CMDQ);
	writel(words, regs + DSI_CMDQ_SIZE);
	writel(1, regs + DSI_START);

	ret = readl_poll_timeout(regs + DSI_INTSTA, status,
				 (status & (DSI_BUSY | DSI_CMD_DONE)) == DSI_CMD_DONE,
				 10, 100000);
	if (ret)
		return dev_err_probe(host->dev, ret, "DSI packet type 0x%02x timed out\n",
				     msg->type);

	return msg->tx_len;
}

static int mt6572_lk_dsi_attach(struct mipi_dsi_host *host,
			       struct mipi_dsi_device *device)
{
	struct mt6572_lk_dsi *dsi = container_of(host, struct mt6572_lk_dsi, host);
	void __iomem *regs = dsi->regs;
	u32 queue[1 + DIV_ROUND_UP(DSI_MAX_PAYLOAD, 4)];
	struct drm_panel *panel;
	u32 mode, start, inten, clock, size, status;
	int ret;

	if (device->channel || device->lanes != 1 ||
	    device->format != MIPI_DSI_FMT_RGB666)
		return -EINVAL;

	panel = of_drm_find_panel(device->dev.of_node);
	if (IS_ERR(panel))
		return PTR_ERR(panel);

	start = readl(regs + DSI_START);
	mode = readl(regs + DSI_MODE_CTRL);
	if (!(start & BIT(0)) || !(mode & DSI_MODE_MASK))
		return dev_err_probe(host->dev, -ENODEV, "LK DSI video link is inactive\n");

	if (mt6572_lk_dsi_adopt_panel(dsi, panel)) {
		dev_info(host->dev, "Keeping LK panel and video active during boot\n");
		goto ready;
	}

	inten = readl(regs + DSI_INTEN);
	clock = readl(regs + DSI_PHY_LCCON);
	size = readl(regs + DSI_CMDQ_SIZE);
	for (size_t i = 0; i < ARRAY_SIZE(queue); i++)
		queue[i] = readl(regs + DSI_CMDQ + i * 4);

	writel(0, regs + DSI_INTEN);
	ret = mt6572_lk_dsi_stop_at_frame_end(regs, mode);
	if (ret) {
		writel(mode, regs + DSI_MODE_CTRL);
		writel(inten, regs + DSI_INTEN);
		return dev_err_probe(host->dev, ret, "DSI video did not stop\n");
	}
	writel(0, regs + DSI_START);
	ret = readl_poll_timeout(regs + DSI_INTSTA, status, !(status & DSI_BUSY),
				 10, 100000);
	if (ret)
		goto restore;
	writel(clock & ~DSI_LC_HS_TX_EN, regs + DSI_PHY_LCCON);

	/* Run the panel prepare callback while the firmware pipeline is idle. */
	dsi->command_mode = true;
	drm_panel_prepare(panel);
	dsi->command_mode = false;
	ret = panel->prepared ? 0 : -EIO;

restore:
	writel(0, regs + DSI_START);
	/* Clear stale pixel alignment before restarting the video stream. */
	if (!ret || (readl(regs + DSI_INTSTA) & DSI_BUSY))
		mt6572_lk_dsi_reset_host(regs);
	for (size_t i = 0; i < ARRAY_SIZE(queue); i++)
		writel(queue[i], regs + DSI_CMDQ + i * 4);
	writel(size, regs + DSI_CMDQ_SIZE);
	writel(readl(regs + DSI_INTSTA) & ~(DSI_CMD_DONE | DSI_VM_DONE), regs + DSI_INTSTA);
	writel(clock, regs + DSI_PHY_LCCON);
	writel(mode, regs + DSI_MODE_CTRL);
	writel(inten, regs + DSI_INTEN);
	writel(start, regs + DSI_START);

	if (ret)
		return dev_err_probe(host->dev, ret, "panel initialization failed\n");

	ret = mt6572_lk_dsi_prepare_scanout(dsi);
	if (ret)
		dev_warn(host->dev, "Failed to prepare LK scanout: %pe\n", ERR_PTR(ret));
	dev_info(host->dev, "Panel initialized, LK video mode resumed\n");

ready:
	/* Keep LK's backlight level when resuming the firmware scanout. */
	dsi->panel = panel;
	WRITE_ONCE(dsi->video_ready, true);
	return 0;
}

static int mt6572_lk_dsi_detach(struct mipi_dsi_host *host,
			       struct mipi_dsi_device *device)
{
	struct mt6572_lk_dsi *dsi = container_of(host, struct mt6572_lk_dsi, host);

	/* Leave the firmware video pipeline running when the client unbinds. */
	WRITE_ONCE(dsi->video_ready, false);
	dsi->panel = NULL;
	return 0;
}

static void mt6572_lk_dsi_context_rw(void __iomem *base, const u16 *offsets,
				     u32 *values, size_t count, bool restore)
{
	for (size_t i = 0; i < count; i++) {
		if (restore)
			writel(values[i], base + offsets[i]);
		else
			values[i] = readl(base + offsets[i]);
	}
}

static void mt6572_lk_dsi_context_xfer(struct mt6572_lk_dsi *dsi, bool restore)
{
	struct mt6572_lk_dsi_context *ctx = &dsi->context;

	mt6572_lk_dsi_context_rw(dsi->regs, mt6572_dsi_offsets, ctx->dsi,
				 ARRAY_SIZE(mt6572_dsi_offsets), restore);
	mt6572_lk_dsi_context_rw(dsi->ovl, mt6572_ovl_offsets, ctx->ovl,
				 ARRAY_SIZE(mt6572_ovl_offsets), restore);
	mt6572_lk_dsi_context_rw(dsi->rdma, mt6572_rdma_offsets, ctx->rdma,
				 ARRAY_SIZE(mt6572_rdma_offsets), restore);
	mt6572_lk_dsi_context_rw(dsi->color, mt6572_color_offsets, ctx->color,
				 ARRAY_SIZE(mt6572_color_offsets), restore);
	mt6572_lk_dsi_context_rw(dsi->bls, mt6572_bls_offsets, ctx->bls,
				 ARRAY_SIZE(mt6572_bls_offsets), restore);
	mt6572_lk_dsi_context_rw(dsi->mutex, mt6572_mutex_offsets, ctx->mutex,
				 ARRAY_SIZE(mt6572_mutex_offsets), restore);
}

static void mt6572_lk_dsi_start_video(struct mt6572_lk_dsi *dsi)
{
	struct mt6572_lk_dsi_context *ctx = &dsi->context;
	void __iomem *regs = dsi->regs;

	writel(0, regs + DSI_START);
	mt6572_lk_dsi_reset_host(regs);
	writel(0, regs + DSI_INTSTA);
	writel(ctx->clock, regs + DSI_PHY_LCCON);
	writel(ctx->mode, regs + DSI_MODE_CTRL);
	writel(ctx->inten, regs + DSI_INTEN);
	writel(ctx->start, regs + DSI_START);
}

static void mt6572_lk_dsi_phy_suspend(struct mt6572_lk_dsi *dsi)
{
	void __iomem *phy = dsi->mipitx;
	u32 *saved = dsi->context.mipitx;

	if (!phy)
		return;

	mt6572_lk_dsi_context_rw(phy, mt6572_mipitx_offsets, saved,
				 ARRAY_SIZE(mt6572_mipitx_offsets), false);
	/* The panel is asleep and the host has stopped HS transmission. */
	writel(saved[5] & ~MIPITX_PLL_EN, phy + MIPITX_PLL);
	usleep_range(1000, 1500);
	writel((saved[6] | MIPITX_PAD_TIE_LOW) & ~MIPITX_HS_BIAS_EN, phy + MIPITX_TOP);
	writel(saved[3] & ~MIPITX_LANE_LDO_EN, phy + MIPITX_CLOCK_LANE);
	writel(saved[4] & ~MIPITX_LANE_LDO_EN, phy + MIPITX_DATA_LANE0);
	writel(saved[1] & ~MIPITX_LDO_EN, phy + MIPITX_LDO);
	writel(MIPITX_PLL_ISOLATE, phy + MIPITX_PLL_POWER);
	usleep_range(1000, 1500);
	writel(saved[0] & ~MIPITX_BANDGAP_EN, phy + MIPITX_BANDGAP);
}

static int mt6572_lk_dsi_phy_resume(struct mt6572_lk_dsi *dsi)
{
	void __iomem *phy = dsi->mipitx;
	const u32 *saved = dsi->context.mipitx;
	u32 status;
	int ret;

	if (!phy)
		return 0;

	trace_suspend_resume(TPS("mt6572_dsi_phy_bandgap"), 0, true);
	writel(saved[0], phy + MIPITX_BANDGAP);
	writel(saved[6] | MIPITX_PAD_TIE_LOW, phy + MIPITX_TOP);
	trace_suspend_resume(TPS("mt6572_dsi_phy_bandgap_delay"), 0, true);
	usleep_range(1000, 1500);
	trace_suspend_resume(TPS("mt6572_dsi_phy_pll_power"), 0, true);
	writel(saved[1], phy + MIPITX_LDO);
	writel(MIPITX_PLL_POWER_ON | MIPITX_PLL_ISOLATE, phy + MIPITX_PLL_POWER);
	ret = readl_poll_timeout(phy + MIPITX_PLL_POWER, status,
				 status & MIPITX_PLL_POWER_ACK, 10, 1000);
	if (ret)
		return ret;

	writel(saved[2] & ~MIPITX_PLL_POWER_ACK, phy + MIPITX_PLL_POWER);
	writel(saved[3], phy + MIPITX_CLOCK_LANE);
	writel(saved[4], phy + MIPITX_DATA_LANE0);
	writel(saved[5], phy + MIPITX_PLL);
	trace_suspend_resume(TPS("mt6572_dsi_phy_pll_delay"), 0, true);
	usleep_range(1000, 1500);
	writel(saved[6], phy + MIPITX_TOP);
	return 0;
}

static int mt6572_lk_dsi_suspend_display(struct device *dev)
{
	struct mt6572_lk_dsi *dsi = dev_get_drvdata(dev);
	struct mt6572_lk_dsi_context *ctx = &dsi->context;
	void __iomem *regs = dsi->regs;
	u32 status;
	int ret;

	if (!dsi->mmsys)
		return 0;
	if (!dsi->video_ready || !dsi->panel->prepared)
		return -EBUSY;

	ctx->mode = readl(regs + DSI_MODE_CTRL);
	ctx->start = readl(regs + DSI_START);
	ctx->inten = readl(regs + DSI_INTEN);
	ctx->clock = readl(regs + DSI_PHY_LCCON);
	if (!(ctx->start & BIT(0)) || !(ctx->mode & DSI_MODE_MASK))
		return -EBUSY;

	for (size_t i = 0; i < ARRAY_SIZE(mt6572_mmsys_offsets); i++) {
		ret = regmap_read(dsi->mmsys, mt6572_mmsys_offsets[i], &ctx->mmsys[i]);
		if (ret)
			return ret;
	}
	ret = regmap_read(dsi->mmsys, MMSYS_CG0, &ctx->cg0);
	if (ret)
		return ret;
	ret = regmap_read(dsi->mmsys, MMSYS_CG1, &ctx->cg1);
	if (ret)
		return ret;

	mt6572_lk_dsi_context_xfer(dsi, false);
	ctx->ovl_enable = readl(dsi->ovl + OVL_ENABLE);
	ctx->ovl_sources = readl(dsi->ovl + OVL_SRC_CON);
	ctx->ovl_logo_rdma = readl(dsi->ovl + OVL_RDMA2_CTRL);
	ctx->ovl_rdma = readl(dsi->ovl + OVL_RDMA3_CTRL);
	ctx->rdma_enable = readl(dsi->rdma + RDMA_GLOBAL_CON);
	ctx->mutex_enable = readl(dsi->mutex + DISP_MUTEX0_EN);

	writel(0, regs + DSI_INTEN);
	ret = mt6572_lk_dsi_stop_at_frame_end(regs, ctx->mode);
	if (ret) {
		writel(ctx->mode, regs + DSI_MODE_CTRL);
		writel(ctx->inten, regs + DSI_INTEN);
		return ret;
	}
	writel(0, regs + DSI_START);
	ret = readl_poll_timeout(regs + DSI_INTSTA, status, !(status & DSI_BUSY),
				 10, 100000);
	if (ret)
		goto restart;

	writel(ctx->clock & ~DSI_LC_HS_TX_EN, regs + DSI_PHY_LCCON);
	dsi->command_mode = true;
	drm_panel_unprepare(dsi->panel);
	dsi->command_mode = false;
	if (dsi->panel->prepared) {
		ret = -EIO;
		goto restart;
	}

	writel(0, regs + DSI_START);
	writel(0, dsi->mutex + DISP_MUTEX0_EN);
	writel(0, dsi->ovl + OVL_SRC_CON);
	writel(0, dsi->ovl + OVL_RDMA2_CTRL);
	writel(0, dsi->ovl + OVL_RDMA3_CTRL);
	writel(0, dsi->ovl + OVL_ENABLE);
	writel(ctx->rdma_enable & ~RDMA_ENGINE_EN, dsi->rdma + RDMA_GLOBAL_CON);
	mt6572_lk_dsi_phy_suspend(dsi);
	clk_disable(dsi->smi);
	dsi->suspended = true;
	return 0;

restart:
	mt6572_lk_dsi_start_video(dsi);
	return ret;
}

static int mt6572_lk_dsi_resume_display(struct device *dev)
{
	struct mt6572_lk_dsi *dsi = dev_get_drvdata(dev);
	struct mt6572_lk_dsi_context *ctx = &dsi->context;
	u32 status;
	int ret;

	if (!dsi->suspended)
		return 0;

	trace_suspend_resume(TPS("mt6572_dsi_smi_clock"), 0, true);
	ret = clk_enable(dsi->smi);
	if (ret)
		return ret;

	ret = mt6572_lk_dsi_phy_resume(dsi);
	if (ret) {
		clk_disable(dsi->smi);
		return ret;
	}

	/* Restore only firmware gates. The SMI and codec clocks use CCF. */
	trace_suspend_resume(TPS("mt6572_dsi_mmsys"), 0, true);
	regmap_write(dsi->mmsys, MMSYS_CG0 + 4, ctx->cg0 & MMSYS_CG0_FIRMWARE);
	regmap_write(dsi->mmsys, MMSYS_CG0 + 8, ~ctx->cg0 & MMSYS_CG0_FIRMWARE);
	regmap_write(dsi->mmsys, MMSYS_CG1 + 4, ctx->cg1 & MMSYS_CG1_FIRMWARE);
	regmap_write(dsi->mmsys, MMSYS_CG1 + 8, ~ctx->cg1 & MMSYS_CG1_FIRMWARE);
	for (size_t i = 0; i < ARRAY_SIZE(mt6572_mmsys_offsets); i++)
		regmap_write(dsi->mmsys, mt6572_mmsys_offsets[i], ctx->mmsys[i]);

	trace_suspend_resume(TPS("mt6572_dsi_context"), 0, true);
	writel(0, dsi->regs + DSI_START);
	writel(0, dsi->regs + DSI_INTEN);
	mt6572_lk_dsi_context_xfer(dsi, true);
	mt6572_lk_dsi_reset_host(dsi->regs);
	writel(ctx->mode & ~DSI_MODE_MASK, dsi->regs + DSI_MODE_CTRL);
	writel(ctx->clock & ~DSI_LC_HS_TX_EN, dsi->regs + DSI_PHY_LCCON);
	dsi->command_mode = true;
	trace_suspend_resume(TPS("mt6572_dsi_panel_prepare"), 0, true);
	drm_panel_prepare(dsi->panel);
	dsi->command_mode = false;

	trace_suspend_resume(TPS("mt6572_dsi_display_path"), 0, true);
	writel(ctx->ovl_logo_rdma, dsi->ovl + OVL_RDMA2_CTRL);
	writel(ctx->ovl_rdma, dsi->ovl + OVL_RDMA3_CTRL);
	writel(ctx->ovl_sources, dsi->ovl + OVL_SRC_CON);
	writel(ctx->ovl_enable, dsi->ovl + OVL_ENABLE);
	writel(ctx->rdma_enable, dsi->rdma + RDMA_GLOBAL_CON);
	writel(ctx->mutex_enable, dsi->mutex + DISP_MUTEX0_EN);

	/* LK starts DSI with the path locked, then releases it to latch SOF. */
	writel(0, dsi->rdma + RDMA_INT_STATUS);
	writel(DISP_MUTEX_REQUEST, dsi->mutex + DISP_MUTEX0_LOCK);
	ret = readl_poll_timeout(dsi->mutex + DISP_MUTEX0_LOCK, status,
				 status & DISP_MUTEX_ACQUIRED, 10, 100000);
	mt6572_lk_dsi_start_video(dsi);
	writel(0, dsi->mutex + DISP_MUTEX0_LOCK);
	dsi->suspended = false;
	if (!dsi->panel->prepared)
		return -EIO;
	if (ret)
		return dev_err_probe(dev, ret, "Could not lock the display path on resume\n");

	trace_suspend_resume(TPS("mt6572_dsi_first_frame"), 0, true);
	ret = readl_poll_timeout(dsi->rdma + RDMA_INT_STATUS, status,
				 status & RDMA_FRAME_START, 10, 100000);
	if (ret)
		return dev_err_probe(dev, ret, "No scanout frame after display resume\n");

	dev_info_once(dev, "Restored LK display pipeline after power loss\n");
	return 0;
}

static int mt6572_lk_dsi_suspend_late(struct device *dev)
{
	struct mt6572_lk_dsi *dsi = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&dsi->flip_lock);
	if (dsi->crtc) {
		if (!wait_for_completion_timeout(&dsi->flip_done,
						 msecs_to_jiffies(FLIP_TIMEOUT_MS))) {
			mutex_unlock(&dsi->flip_lock);
			return -ETIMEDOUT;
		}
		mt6572_lk_scanout_stop(dsi);
	}

	ret = mt6572_lk_dsi_suspend_display(dev);
	if (dsi->crtc && (ret || !dsi->suspended))
		mt6572_lk_scanout_start(dsi);
	mutex_unlock(&dsi->flip_lock);
	return ret;
}

static int mt6572_lk_dsi_resume_early(struct device *dev)
{
	struct mt6572_lk_dsi *dsi = dev_get_drvdata(dev);
	int ret;

	trace_suspend_resume(TPS("mt6572_dsi_flip_lock"), 0, true);
	mutex_lock(&dsi->flip_lock);
	ret = mt6572_lk_dsi_resume_display(dev);
	if (dsi->crtc && !ret && !dsi->scanout_running) {
		trace_suspend_resume(TPS("mt6572_dsi_scanout_irq"), 0, true);
		mt6572_lk_scanout_start(dsi);
	}
	mutex_unlock(&dsi->flip_lock);
	return ret;
}

static int mt6572_lk_dsi_prepare(struct device *dev)
{
	struct mt6572_lk_dsi *dsi = dev_get_drvdata(dev);

	dsi->suspend_boot_offset = ktime_mono_to_any(0, TK_OFFS_BOOT);
	return 0;
}

static void mt6572_lk_dsi_complete(struct device *dev)
{
	struct mt6572_lk_dsi *dsi = dev_get_drvdata(dev);
	void __iomem *regs = dsi->regs;
	u32 mode, start, inten, status;
	int ret;

	/* The RTC may account for sleep in its regular resume callback. */
	if (dsi->mmsys || !dsi->video_ready ||
	    pm_suspend_target_state != PM_SUSPEND_MEM ||
	    ktime_mono_to_any(0, TK_OFFS_BOOT) == dsi->suspend_boot_offset)
		return;

	mode = readl(regs + DSI_MODE_CTRL);
	start = readl(regs + DSI_START);
	if (!(mode & DSI_MODE_MASK) || !(start & BIT(0)))
		return;

	/* The retained LK pipeline still runs. Stop it at the end of a frame. */
	inten = readl(regs + DSI_INTEN);
	writel(0, regs + DSI_INTEN);
	ret = mt6572_lk_dsi_stop_at_frame_end(regs, mode);
	if (ret) {
		writel(mode, regs + DSI_MODE_CTRL);
		writel(inten, regs + DSI_INTEN);
		dev_warn_ratelimited(dev, "DSI frame did not end on resume\n");
		return;
	}

	writel(0, regs + DSI_START);
	ret = readl_poll_timeout(regs + DSI_INTSTA, status, !(status & DSI_BUSY),
				 10, 100000);
	if (!ret)
		mt6572_lk_dsi_reset_host(regs);
	writel(readl(regs + DSI_INTSTA) & ~DSI_VM_DONE, regs + DSI_INTSTA);
	writel(mode, regs + DSI_MODE_CTRL);
	writel(inten, regs + DSI_INTEN);
	writel(start, regs + DSI_START);

	if (ret)
		dev_warn_ratelimited(dev, "DSI host did not become idle on resume\n");
	else
		dev_info_once(dev, "DSI host reset after deep suspend\n");
}

static const struct dev_pm_ops mt6572_lk_dsi_pm_ops = {
	.prepare = mt6572_lk_dsi_prepare,
	.complete = mt6572_lk_dsi_complete,
	LATE_SYSTEM_SLEEP_PM_OPS(mt6572_lk_dsi_suspend_late,
				 mt6572_lk_dsi_resume_early)
};

static const struct mipi_dsi_host_ops mt6572_lk_dsi_ops = {
	.attach = mt6572_lk_dsi_attach,
	.detach = mt6572_lk_dsi_detach,
	.transfer = mt6572_lk_dsi_transfer,
};

static int mt6572_lk_dsi_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *android;
	struct mt6572_lk_dsi *dsi;
	struct resource scanout;
	int ret;

	dsi = devm_kzalloc(dev, sizeof(*dsi), GFP_KERNEL);
	if (!dsi)
		return -ENOMEM;

	android = of_find_node_by_path("/firmware/android");
	if (android) {
		dsi->charger_boot = of_property_match_string(android, "mode", "charger") == 0;
		of_node_put(android);
	}

	mutex_init(&dsi->flip_lock);
	spin_lock_init(&dsi->irq_lock);
	init_completion(&dsi->flip_done);
	init_completion(&dsi->period_done);
	complete_all(&dsi->flip_done);

	dsi->regs = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(dsi->regs))
		return PTR_ERR(dsi->regs);

	if (platform_get_resource_byname(pdev, IORESOURCE_MEM, "ovl")) {
		dsi->ovl = devm_platform_ioremap_resource_byname(pdev, "ovl");
		if (IS_ERR(dsi->ovl))
			return PTR_ERR(dsi->ovl);

		dsi->mutex = devm_platform_ioremap_resource_byname(pdev, "mutex");
		if (IS_ERR(dsi->mutex))
			return PTR_ERR(dsi->mutex);

		if (platform_get_resource_byname(pdev, IORESOURCE_MEM, "rdma")) {
			dsi->rdma = devm_platform_ioremap_resource_byname(pdev, "rdma");
			if (IS_ERR(dsi->rdma))
				return PTR_ERR(dsi->rdma);
		}

		ret = of_reserved_mem_region_to_resource(dev->of_node, 0, &scanout);
		if (ret)
			return dev_err_probe(dev, ret, "Missing LK scanout region\n");
		dsi->scanout = scanout.start;
	}

	if (of_property_present(dev->of_node, "mediatek,mmsys")) {
		if (!dsi->rdma)
			return -EINVAL;
		dsi->color = devm_platform_ioremap_resource_byname(pdev, "color");
		if (IS_ERR(dsi->color))
			return PTR_ERR(dsi->color);
		dsi->bls = devm_platform_ioremap_resource_byname(pdev, "bls");
		if (IS_ERR(dsi->bls))
			return PTR_ERR(dsi->bls);
		dsi->mmsys = syscon_regmap_lookup_by_phandle(dev->of_node, "mediatek,mmsys");
		if (IS_ERR(dsi->mmsys))
			return PTR_ERR(dsi->mmsys);
		dsi->smi = devm_clk_get_enabled(dev, "smi");
		if (IS_ERR(dsi->smi))
			return dev_err_probe(dev, PTR_ERR(dsi->smi), "Cannot enable SMI clock\n");
	}
	if (platform_get_resource_byname(pdev, IORESOURCE_MEM, "mipitx")) {
		dsi->mipitx = devm_platform_ioremap_resource_byname(pdev, "mipitx");
		if (IS_ERR(dsi->mipitx))
			return PTR_ERR(dsi->mipitx);
	}

	if (of_property_present(dev->of_node, "interrupts")) {
		if (!dsi->rdma)
			return -EINVAL;
		dsi->irq = platform_get_irq(pdev, 0);
		if (dsi->irq < 0)
			return dsi->irq;

		writel(0, dsi->rdma + RDMA_INT_ENABLE);
		writel(0, dsi->rdma + RDMA_INT_STATUS);
		ret = devm_request_irq(dev, dsi->irq, mt6572_lk_frame_irq, 0, "mt6572-rdma", dsi);
		if (ret)
			return dev_err_probe(dev, ret, "Cannot request RDMA frame interrupt\n");
	}

	platform_set_drvdata(pdev, dsi);
	dsi->host.dev = dev;
	dsi->host.ops = &mt6572_lk_dsi_ops;

	return mipi_dsi_host_register(&dsi->host);
}

static void mt6572_lk_dsi_remove(struct platform_device *pdev)
{
	struct mt6572_lk_dsi *dsi = platform_get_drvdata(pdev);

	mipi_dsi_host_unregister(&dsi->host);
}

static const struct of_device_id mt6572_lk_dsi_of_match[] = {
	{ .compatible = "mediatek,mt6572-dsi-lk" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6572_lk_dsi_of_match);

static struct platform_driver mt6572_lk_dsi_driver = {
	.probe = mt6572_lk_dsi_probe,
	.remove = mt6572_lk_dsi_remove,
	.driver = {
		.name = "mt6572-lk-dsi",
		.of_match_table = mt6572_lk_dsi_of_match,
		.pm = pm_sleep_ptr(&mt6572_lk_dsi_pm_ops),
	},
};
module_platform_driver(mt6572_lk_dsi_driver);

MODULE_DESCRIPTION("MT6572 MIPI DSI command host for an LK-initialized display");
MODULE_LICENSE("GPL");
