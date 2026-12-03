/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __MTK_CA7_SUSPEND_H
#define __MTK_CA7_SUSPEND_H

#define MT6572_TRACE_PREPARE	0x5a657201
#define MT6572_TRACE_CONTEXT	0x5a657202
#define MT6572_TRACE_WFI	0x5a657203
#define MT6572_TRACE_WFI_RETURN	0x5a657204
#define MT6572_TRACE_RESUME	0x5a657205
#define MT6572_TRACE_RESTORED	0x5a657206

#ifndef __ASSEMBLY__
#include <linux/types.h>

#define MTK_CA7_BANKED_REGS	21

extern u32 mtk_ca7_saved_l2ctlr;
extern u32 mt6572_suspend_trace_phys;
void mt6572_cpu0_resume(void);
void mtk_ca7_cpu_resume(void);
void mtk_ca7_save_banked(u32 regs[MTK_CA7_BANKED_REGS]);
void mtk_ca7_restore_banked(u32 regs[MTK_CA7_BANKED_REGS]);
#endif

#endif
