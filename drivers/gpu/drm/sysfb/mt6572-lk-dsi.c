// SPDX-License-Identifier: GPL-2.0-only
/*
 * Command transfers for a display pipeline still scanning out from LK's
 * framebuffer. LK provides the video timing and D-PHY setup.
 */

#include <linux/bitfield.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/suspend.h>
#include <linux/timekeeping.h>

#include <drm/drm_mipi_dsi.h>
#include <drm/drm_panel.h>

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
#define OVL_L3_CON		0x090
#define OVL_L3_SRCKEY_EN	BIT(30)
#define OVL_L3_SRC_SIZE		0x098
#define OVL_L3_OFFSET		0x09c
#define OVL_L3_ADDR		0x0a0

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

struct mt6572_lk_dsi {
	struct mipi_dsi_host host;
	void __iomem *regs;
	void __iomem *ovl;
	void __iomem *mutex;
	void __iomem *rdma;
	resource_size_t scanout;
	ktime_t suspend_boot_offset;
	bool command_mode;
	bool video_ready;
};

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

static int mt6572_lk_dsi_handoff_scanout(struct mt6572_lk_dsi *dsi)
{
	void __iomem *ovl = dsi->ovl;
	void __iomem *mutex = dsi->mutex;
	void __iomem *rdma = dsi->rdma;
	u32 sources, layer, roi, status;
	u32 commit = DISP_MUTEX_OVL;
	u32 rdma_size = 0, height = 0;
	int ret;

	if (!ovl)
		return 0;

	sources = readl(ovl + OVL_SRC_CON);
	layer = readl(ovl + OVL_L3_CON);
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

	if (readl(mutex + DISP_MUTEX0_LOCK))
		return -EBUSY;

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

	/* The running video pipeline latches changes on mutex release. */
	writel(DISP_MUTEX_REQUEST, mutex + DISP_MUTEX0_LOCK);
	ret = readl_poll_timeout(mutex + DISP_MUTEX0_LOCK, status,
				 status & DISP_MUTEX_ACQUIRED, 10, 100000);
	if (!ret) {
		writel(sources & ~OVL_LAYER_LOGO, ovl + OVL_SRC_CON);
		writel(layer & ~OVL_L3_SRCKEY_EN, ovl + OVL_L3_CON);
		if (height) {
			writel((rdma_size & ~RDMA_HEIGHT) | FIELD_PREP(RDMA_HEIGHT, height),
			       rdma + RDMA_SIZE_CON1);
			commit |= DISP_MUTEX_RDMA;
		}
	}
	writel(0, mutex + DISP_MUTEX0_LOCK);
	if (ret)
		return ret;

	ret = readl_poll_timeout(mutex + DISP_MUTEX0_LOCK, status,
				 !(status & DISP_MUTEX_ACQUIRED), 10, 100000);
	if (ret)
		return ret;

	ret = readl_poll_timeout(mutex + DISP_MUTEX_COMMIT, status,
				 !(status & commit), 10, 100000);
	if (!ret && height)
		dev_info(dsi->host.dev, "Initialized LK direct-link RDMA height to %u lines\n",
			 height);
	return ret;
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

	ret = mt6572_lk_dsi_handoff_scanout(dsi);
	if (ret)
		dev_warn(host->dev, "Failed to retire LK logo layer: %pe\n", ERR_PTR(ret));
	else if (dsi->ovl)
		dev_info(host->dev, "LK logo layer retired\n");

	/* Keep LK's backlight level when resuming the firmware scanout. */
	dsi->video_ready = true;
	dev_info(host->dev, "Panel initialized, LK video mode resumed\n");
	return 0;
}

static int mt6572_lk_dsi_detach(struct mipi_dsi_host *host,
			       struct mipi_dsi_device *device)
{
	struct mt6572_lk_dsi *dsi = container_of(host, struct mt6572_lk_dsi, host);

	/* Leave the firmware video pipeline running when the client unbinds. */
	dsi->video_ready = false;
	return 0;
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
	if (!dsi->video_ready || pm_suspend_target_state != PM_SUSPEND_MEM ||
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
};

static const struct mipi_dsi_host_ops mt6572_lk_dsi_ops = {
	.attach = mt6572_lk_dsi_attach,
	.detach = mt6572_lk_dsi_detach,
	.transfer = mt6572_lk_dsi_transfer,
};

static int mt6572_lk_dsi_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt6572_lk_dsi *dsi;
	struct resource scanout;
	int ret;

	dsi = devm_kzalloc(dev, sizeof(*dsi), GFP_KERNEL);
	if (!dsi)
		return -ENOMEM;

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
