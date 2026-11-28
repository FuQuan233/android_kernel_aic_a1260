/* mt6627_fm_config.c
 *
 * (C) Copyright 2011
 * MediaTek <www.MediaTek.com>
 * hongcheng <hongcheng.xia@MediaTek.com>
 *
 * FM Radio Driver
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */
#include <linux/string.h>
#include <linux/slab.h>

#include "fm_typedef.h"
#include "fm_rds.h"
#include "fm_dbg.h"
#include "fm_err.h"
#include "fm_stdlib.h"
#include "fm_patch.h"
#include "fm_config.h"
//#include "fm_cust_cfg.h"
#include "mt6627_fm_cust_cfg.h"
fm_cust_cfg mt6627_fm_config;
//static fm_s32 fm_index = 0;

static fm_s32 MT6627fm_cust_config_default(fm_cust_cfg *cfg)
{
    FMR_ASSERT(cfg);

    cfg->rx_cfg.long_ana_rssi_th = FM_RX_RSSI_TH_LONG_MT6627;
    cfg->rx_cfg.short_ana_rssi_th = FM_RX_RSSI_TH_SHORT_MT6627;
    cfg->rx_cfg.desene_rssi_th = FM_RX_DESENSE_RSSI_MT6627;
    cfg->rx_cfg.pamd_th = FM_RX_PAMD_TH_MT6627;
    cfg->rx_cfg.mr_th = FM_RX_MR_TH_MT6627;
    cfg->rx_cfg.atdc_th = FM_RX_ATDC_TH_MT6627;
    cfg->rx_cfg.prx_th = FM_RX_PRX_TH_MT6627;
    cfg->rx_cfg.smg_th = FM_RX_SMG_TH_MT6627;
    cfg->rx_cfg.deemphasis = FM_RX_DEEMPHASIS_MT6627;
	cfg->rx_cfg.osc_freq = FM_RX_OSC_FREQ_MT6627;

    return 0;
}

fm_s32 MT6627fm_cust_config_setup(const fm_s8 *filepath)
{
	/* Defaults match the Z1 factory FM profile. */
	MT6627fm_cust_config_default(&mt6627_fm_config);
	return 0;
}
