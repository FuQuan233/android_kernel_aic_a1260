// SPDX-License-Identifier: GPL-2.0-only

#include <linux/delay.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/reset.h>

#include <drm/drm_connector.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

struct jiabo_z1_panel {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct reset_control *reset;
};

static int jiabo_z1_panel_prepare(struct drm_panel *panel)
{
	struct jiabo_z1_panel *ctx = container_of(panel, struct jiabo_z1_panel, panel);
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };
	int ret;

	/* st7785m_qvga_dsi_vdo_hsd lcm_init(): high 20, low 20, high 120 ms. */
	ret = reset_control_deassert(ctx->reset);
	if (ret)
		return ret;
	msleep(20);
	ret = reset_control_assert(ctx->reset);
	if (ret)
		return ret;
	msleep(20);
	ret = reset_control_deassert(ctx->reset);
	if (ret)
		return ret;
	msleep(120);

	/*
	 * Preserve the Z1 factory sequence byte for byte. Its DSI transport
	 * uses DCS writes for commands below 0xb0 and generic writes for the
	 * manufacturer registers, including the zero bytes in their payloads.
	 */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x11, 0x00);
	mipi_dsi_msleep(&dsi_ctx, 120);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x36, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x3a, 0x00, 0x06);
	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0xb0, 0x00, 0x10);
	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0xb2, 0x00, 0x0c, 0x00, 0x0c,
					 0x00, 0x00, 0x00, 0x33, 0x00, 0x33);
	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0xb7, 0x00, 0x35);
	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0xbb, 0x00, 0x29);
	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0xc0, 0x00, 0x2c);
	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0xc2, 0x00, 0x01);
	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0xc3, 0x00, 0x15);
	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0xc4, 0x00, 0x20);
	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0xc6, 0x00, 0x0f);
	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0xd0, 0x00, 0xa4, 0x00, 0xa1);
	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0xd6, 0x00, 0xa1);
	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0xe0, 0x00, 0xd0, 0x00, 0x09,
					 0x00, 0x0f, 0x00, 0x09, 0x00, 0x09,
					 0x00, 0x16, 0x00, 0x35, 0x00, 0x44,
					 0x00, 0x4d, 0x00, 0x28, 0x00, 0x13,
					 0x00, 0x13, 0x00, 0x2d, 0x00, 0x30);
	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0xe1, 0x00, 0xd0, 0x00, 0x06,
					 0x00, 0x0c, 0x00, 0x0b, 0x00, 0x09,
					 0x00, 0x05, 0x00, 0x35, 0x00, 0x33,
					 0x00, 0x4d, 0x00, 0x3a, 0x00, 0x18,
					 0x00, 0x17, 0x00, 0x2d, 0x00, 0x2f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x21, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x29, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x2c, 0x00);
	mipi_dsi_msleep(&dsi_ctx, 20);

	if (dsi_ctx.accum_err)
		return dsi_ctx.accum_err;

	dev_info(panel->dev, "ST7785M initialized with the factory command sequence\n");
	return 0;
}

static int jiabo_z1_panel_unprepare(struct drm_panel *panel)
{
	struct jiabo_z1_panel *ctx = container_of(panel, struct jiabo_z1_panel, panel);
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x28, 0x00);
	mipi_dsi_msleep(&dsi_ctx, 120);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x10, 0x00);
	mipi_dsi_msleep(&dsi_ctx, 120);

	return dsi_ctx.accum_err;
}

static const struct drm_display_mode jiabo_z1_mode = {
	.clock = 5702,
	.hdisplay = 240,
	.hsync_start = 260,
	.hsync_end = 262,
	.htotal = 282,
	.vdisplay = 320,
	.vsync_start = 328,
	.vsync_end = 331,
	.vtotal = 337,
};

static int jiabo_z1_panel_get_modes(struct drm_panel *panel,
				    struct drm_connector *connector)
{
	return drm_connector_helper_get_modes_fixed(connector, &jiabo_z1_mode);
}

static const struct drm_panel_funcs jiabo_z1_panel_funcs = {
	.prepare = jiabo_z1_panel_prepare,
	.unprepare = jiabo_z1_panel_unprepare,
	.get_modes = jiabo_z1_panel_get_modes,
};

static int jiabo_z1_panel_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct jiabo_z1_panel *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct jiabo_z1_panel, panel,
				   &jiabo_z1_panel_funcs, DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ctx->reset = devm_reset_control_get_exclusive(dev, NULL);
	if (IS_ERR(ctx->reset))
		return dev_err_probe(dev, PTR_ERR(ctx->reset), "failed to get panel reset\n");

	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);
	dsi->lanes = 1;
	dsi->format = MIPI_DSI_FMT_RGB666;
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_LPM;

	ret = drm_panel_of_backlight(&ctx->panel);
	if (ret)
		return dev_err_probe(dev, ret, "failed to find panel backlight\n");

	drm_panel_add(&ctx->panel);
	ret = mipi_dsi_attach(dsi);
	if (ret) {
		drm_panel_remove(&ctx->panel);
		return dev_err_probe(dev, ret, "failed to attach panel\n");
	}

	return 0;
}

static void jiabo_z1_panel_remove(struct mipi_dsi_device *dsi)
{
	struct jiabo_z1_panel *ctx = mipi_dsi_get_drvdata(dsi);

	if (dsi->attached)
		mipi_dsi_detach(dsi);
	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id jiabo_z1_panel_of_match[] = {
	{ .compatible = "jiabo,z1-st7785m" },
	{ }
};
MODULE_DEVICE_TABLE(of, jiabo_z1_panel_of_match);

static struct mipi_dsi_driver jiabo_z1_panel_driver = {
	.probe = jiabo_z1_panel_probe,
	.remove = jiabo_z1_panel_remove,
	.driver = {
		.name = "panel-jiabo-z1",
		.of_match_table = jiabo_z1_panel_of_match,
	},
};
module_mipi_dsi_driver(jiabo_z1_panel_driver);

MODULE_DESCRIPTION("Jiabo Z1 Sitronix ST7785M panel");
MODULE_LICENSE("GPL");
