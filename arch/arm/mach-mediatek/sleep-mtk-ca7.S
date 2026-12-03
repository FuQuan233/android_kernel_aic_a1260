/* SPDX-License-Identifier: GPL-2.0-only */
/* Banked-register and L2 helpers based on MediaTek's 2016 MT6580 BSP. */
/* Copyright (c) 2016 MediaTek Inc. */
#include <linux/linkage.h>
#include <linux/soc/mediatek/mtk-ca7-suspend.h>
#include <asm/assembler.h>

	.text
	.arm

#ifdef CONFIG_MTK_MT6572_SPM
ENTRY(mt6572_cpu0_resume)
	/* SRAMROM enters here with the MMU off. */
	ldr_l	r0, mt6572_suspend_trace_phys
	cmp	r0, #0
	beq	1f
	movw	r1, #:lower16:MT6572_TRACE_RESUME
	movt	r1, #:upper16:MT6572_TRACE_RESUME
	str	r1, [r0]
	dsb	sy
1:	b	mtk_ca7_cpu_resume
ENDPROC(mt6572_cpu0_resume)
#endif

ENTRY(mtk_ca7_cpu_resume)
	/* Restore writable L2 control before cpu_resume enables caches. */
	ldr_l	r0, mtk_ca7_saved_l2ctlr
	mrc	p15, 1, r1, c9, c0, 2
	mov	r3, r1
	movw	r2, #0xffff
	movt	r2, #0x0003
	and	r0, r0, r2
	bic	r1, r1, r2
	orr	r0, r0, r1
	cmp	r0, r3
	mcrne	p15, 1, r0, c9, c0, 2
	dsb
	isb
	b	cpu_resume_arm
ENDPROC(mtk_ca7_cpu_resume)

ENTRY(mtk_ca7_save_banked)
	mrs	r2, cpsr
	cps	#0x1f
	stmia	r0!, {sp, lr}
	cps	#0x17
	str	sp, [r0], #4
	mrs	r3, spsr
	stmia	r0!, {r3, lr}
	cps	#0x1b
	str	sp, [r0], #4
	mrs	r3, spsr
	stmia	r0!, {r3, lr}
	cps	#0x12
	str	sp, [r0], #4
	mrs	r3, spsr
	stmia	r0!, {r3, lr}
	cps	#0x11
	str	sp, [r0], #4
	mrs	r3, spsr
	stmia	r0!, {r3, r8-r12, lr}
	msr	cpsr_cxsf, r2
	mrs	r3, spsr
	stmia	r0!, {r2, r3}
	dsb
	bx	lr
ENDPROC(mtk_ca7_save_banked)

ENTRY(mtk_ca7_restore_banked)
	mrs	r2, cpsr
	cps	#0x1f
	ldmia	r0!, {sp, lr}
	cps	#0x17
	ldr	sp, [r0], #4
	ldmia	r0!, {r3, lr}
	msr	spsr_fsxc, r3
	cps	#0x1b
	ldr	sp, [r0], #4
	ldmia	r0!, {r3, lr}
	msr	spsr_fsxc, r3
	cps	#0x12
	ldr	sp, [r0], #4
	ldmia	r0!, {r3, lr}
	msr	spsr_fsxc, r3
	cps	#0x11
	ldr	sp, [r0], #4
	ldmia	r0!, {r3, r8-r12, lr}
	msr	spsr_fsxc, r3
	msr	cpsr_cxsf, r2
	ldmia	r0!, {r2, r3}
	msr	spsr_fsxc, r3
	msr	cpsr_fsxc, r2
	dsb
	bx	lr
ENDPROC(mtk_ca7_restore_banked)

	.data
	.align 2
SYM_DATA_START(mtk_ca7_saved_l2ctlr)
	.long	0
SYM_DATA_END(mtk_ca7_saved_l2ctlr)
