/* SPDX-License-Identifier: (GPL-2.0-only OR BSD-2-Clause) */
#ifndef _DT_BINDINGS_CLOCK_MEDIATEK_MT6572_H
#define _DT_BINDINGS_CLOCK_MEDIATEK_MT6572_H

/* IDs follow the MT6572 community clock driver. */
#define CLK_TOP_UNIV_48M_SEL	1
#define CLK_TOP_MSDC0_SEL	29
#define CLK_TOP_MFG_MM		43
#define CLK_TOP_APDMA		58
#define CLK_TOP_I2C0		59
#define CLK_TOP_I2C1		60
#define CLK_TOP_PWM		64
#define CLK_TOP_USB		68
#define CLK_TOP_MSDC0		71
#define CLK_TOP_BTIF		72
#define CLK_TOP_SPM		73

/* Additional output for assigning the MSDC0 mux parent. */
#define CLK_TOP_UNIVPLL_D6	74
#define CLK_TOP_AUDIO		75
#define CLK_TOP_MEMSLP_DLYER	76
#define CLK_TOP_THERM		77
#define CLK_TOP_AUXADC		78
#define CLK_TOP_CPU		79

/* Multimedia clock controller outputs. */
#define CLK_MM_SMI_COMMON	0
#define CLK_MM_SMI_LARB0	1
#define CLK_MM_VCODEC		2

#endif
