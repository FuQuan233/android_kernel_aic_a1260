/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __LINUX_MFD_MT6323_CHARGER_H
#define __LINUX_MFD_MT6323_CHARGER_H

#include <linux/kconfig.h>
#include <linux/types.h>

struct device;

#if IS_REACHABLE(CONFIG_CHARGER_MT6323)
bool mt6323_charger_usb_sleep_ready(struct device *dev);
#else
static inline bool mt6323_charger_usb_sleep_ready(struct device *dev)
{
	return false;
}
#endif

#endif
