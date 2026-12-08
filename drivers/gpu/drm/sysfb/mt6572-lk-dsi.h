/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef MT6572_LK_DSI_H
#define MT6572_LK_DSI_H

#include <linux/errno.h>
#include <linux/kconfig.h>
#include <linux/stddef.h>
#include <linux/types.h>

struct device;
struct drm_crtc;
struct mt6572_lk_dsi;
struct resource;

#if IS_REACHABLE(CONFIG_DRM_MT6572_LK_DSI)
struct mt6572_lk_dsi *mt6572_lk_scanout_get(struct device *dev);
int mt6572_lk_scanout_init(struct mt6572_lk_dsi *dsi, struct drm_crtc *crtc,
			   const struct resource *mem, unsigned int pitch, unsigned int height,
			   u32 *period_ns, bool *logo_active);
int mt6572_lk_scanout_begin(struct mt6572_lk_dsi *dsi, size_t *offset);
int mt6572_lk_scanout_end(struct mt6572_lk_dsi *dsi, bool flip);
void mt6572_lk_scanout_vblank(struct mt6572_lk_dsi *dsi, bool enable);
void mt6572_lk_scanout_charger_backlight(struct mt6572_lk_dsi *dsi, bool enable);
#else
static inline struct mt6572_lk_dsi *mt6572_lk_scanout_get(struct device *dev)
{
	return NULL;
}

static inline int mt6572_lk_scanout_init(struct mt6572_lk_dsi *dsi, struct drm_crtc *crtc,
					const struct resource *mem, unsigned int pitch,
					unsigned int height, u32 *period_ns, bool *logo_active)
{
	return -ENODEV;
}

static inline int mt6572_lk_scanout_begin(struct mt6572_lk_dsi *dsi, size_t *offset)
{
	return -ENODEV;
}

static inline int mt6572_lk_scanout_end(struct mt6572_lk_dsi *dsi, bool flip)
{
	return -ENODEV;
}

static inline void mt6572_lk_scanout_vblank(struct mt6572_lk_dsi *dsi, bool enable)
{
}

static inline void mt6572_lk_scanout_charger_backlight(struct mt6572_lk_dsi *dsi,
						      bool enable)
{
}
#endif

#endif
