// SPDX-License-Identifier: GPL-2.0-only
/*
 * MT6572 system sleep using the MediaTek BSP PCM. CPU0 and the memory
 * fabric can power down after the secondary CPU is offline.
 */
#include <linux/clk.h>
#include <linux/bitfield.h>
#include <linux/console.h>
#include <linux/moduleparam.h>
#include <linux/of_irq.h>
#include <linux/cpu.h>
#include <linux/cpu_pm.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/irqchip/arm-gic.h>
#include <linux/mfd/mt6323/registers.h>
#include <linux/of_address.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/regmap.h>
#include <linux/soc/mediatek/mtk-ca7-suspend.h>
#include <linux/spinlock.h>
#include <linux/suspend.h>
#include <trace/events/power.h>

#include <asm/arch_timer.h>
#include <asm/cacheflush.h>
#include <asm/cp15.h>
#include <asm/irqflags.h>
#include <asm/memory.h>
#include <asm/proc-fns.h>
#include <asm/smp_plat.h>
#include <asm/suspend.h>
#include <asm/system_misc.h>

#include "mt6572-spm-pcm.h"

#define SPM_POWERON_CONFIG	0x000
#define SPM_POWER_ON_VAL0	0x010
#define SPM_POWER_ON_VAL1	0x014
#define SPM_CLK_SETTLE		0x100
#define SPM_PCM_CON0		0x310
#define SPM_PCM_CON1		0x314
#define SPM_PCM_IM_PTR		0x318
#define SPM_PCM_IM_LEN		0x31c
#define SPM_PCM_DATA_INI	0x320
#define SPM_PCM_PAUSE_MASK	0x354
#define SPM_PCM_PWR_IO_EN	0x358
#define SPM_PCM_TIMER		0x35c
#define SPM_PCM_TIMER_OUT	0x360
#define SPM_PCM_R12		0x3b0
#define SPM_PCM_R13		0x3b4
#define SPM_PCM_PC		0x3bc
#define SPM_PCM_EVENT_STA	0x3c0
#define SPM_PCM_FSM		0x3c4
#define SPM_CLK_CON		0x400
#define SPM_APMCU_PWRCTL	0x600
#define SPM_AP_STANDBY		0x608
#define SPM_PWR_STATUS		0x60c
#define SPM_PWR_STATUS_2ND	0x610
#define SPM_WAKE_MASK		0x810
#define SPM_CPU_WAKE		0x814
#define SPM_ISR_MASK		0x900
#define SPM_ISR_STATUS		0x904
#define SPM_ISR_RAW		0x910
#define SPM_PCM_SRC_REQ		0xb04
#define SPM_CORE0_WFI_SEL	0xf00
#define SPM_CORE1_WFI_SEL	0xf04

#define PCM_KEY			(0xb16 << 16)
#define PCM_KICK		BIT(0)
#define PCM_IM_KICK		BIT(1)
#define PCM_IM_SLEEP_DVS	BIT(3)
#define PCM_RESET		BIT(15)
#define PCM_MIF_APBEN		BIT(3)
#define PCM_TIMER_EN		BIT(5)
#define PCM_IM_NONRP_EN		BIT(6)
#define PCM_FSM_IDLE		0x48490
#define PCM_IM_STATE_MASK	GENMASK(9, 7)
#define PCM_IM_READY		BIT(9)
#define PCM_R0_SYNC		BIT(16)
#define PCM_R7_SYNC		BIT(23)
#define PCM_POWER_IO		(BIT(0) | BIT(1) | BIT(2) | BIT(7))
#define PCM_UART_OFF_REQ	BIT(0)
#define PCM_UART_OFF_ACK	BIT(20)
#define PCM_RETURN		BIT(3)
#define PCM_EVENT_ABORT		BIT(16)
#define PCM_EVENT_SLEEP		BIT(20)
#define CLK_DISABLE_DORM_PWR	BIT(14)
#define CLK_DISABLE_INFRA_PWR	BIT(15)
#define CLK_SETTLE_FROM_MD	BIT(4)
#define CLK_LOCK_INFRA_DCM	BIT(5)
#define CLK_SRCLKENA_MASK	BIT(6)
#define CLK_CXO32K_REMOVE_MD	BIT(9)
#define CLK_SETTLE_TICKS	99
#define STANDBY_MD_CONN_REQ	GENMASK(20, 19)
#define STANDBY_SCU_L2_WFI	GENMASK(6, 5)
#define STANDBY_WFI_AND		BIT(4)

#define SPM_MD1_ON		BIT(0)
#define SPM_CPU1_ON		BIT(11)
/* RTC, power key and charger all reach the PCM over EINT. */
#define SPM_WAKE_SOURCES	(BIT(0) | BIT(2) | BIT(5) | BIT(10) | BIT(14))
#define SPM_WAKE_GPT		BIT(4)
#define GIC_MAX_BANKS		32
#define MT6572_PHYS_TIMER_PPI	29
#define TIMER_TEST_TICKS	256
#define TIMER_TEST_LOOPS	8192

#define MT6572_SRAMROM		0x10001400
#define MT6572_MCUSYS		0x10200000
#define MT6572_WATCHDOG		0x10007000
#define BOOT_SLV_CFG		0x00
#define BOOT_SLV_ADDR		0x04
#define BOOT_SLV_CFG_KEY	0x13800000
#define BOOT_SLV_CFG_EN		BIT(0)
#define L2_NO_INVALIDATE	BIT(4)

#define WDT_MODE		0x00
#define WDT_LENGTH		0x04
#define WDT_RELOAD		0x08
#define WDT_MODE_EN		BIT(0)
#define WDT_MODE_EXRST_EN	BIT(2)
#define WDT_MODE_IRQ		BIT(3)
#define WDT_MODE_DUAL		BIT(6)
#define WDT_MODE_KEY		0x22000000
#define WDT_LENGTH_KEY		0x8
#define WDT_RELOAD_KEY		0x1971
#define WDT_GUARD_SECONDS	25

#define BUCK_VOSEL		GENMASK(6, 0)
#define BUCK_HW_VOSEL		BIT(1)
#define BUCK_SLEEP_SOURCE	GENMASK(5, 4)
#define BUCK_FALL_RATE		GENMASK(6, 0)
#define BUCK_FALL_ENABLE	BIT(7)
#define BUCK_RISE_RATE		GENMASK(14, 8)
#define BUCK_RISE_ENABLE	BIT(15)
#define BUCK_TRANS_DELAY	GENMASK(1, 0)
#define BUCK_TRANS_ENABLE	GENMASK(5, 4)
#define BUCK_SLEEP_ENABLE	BIT(8)
#define PMIC_SRCLKEN_HW		BIT(4)
#define PMIC_OSC_HW		BIT(5)
#define PMIC_LDO_LP_HW		BIT(0)
#define PMIC_VTCXO_ENABLE	BIT(10)
#define PMIC_VTCXO_ON_CTRL	BIT(11)
#define PMIC_CLKSQ_AUX_EN	BIT(1)
#define PMIC_RTC_75K_PDN	BIT(6)
#define PMIC_DRV_32K_PDN	BIT(11)
#define PMIC_BUCK_32K_PDN	BIT(15)
#define PMIC_EFUSE_CK_PDN	BIT(12)
#define PMIC_AUXADC_WAKE_PDN	BIT(15)
#define PMIC_AUXADC_SDM_PDN	BIT(4)
#define PMIC_AUXADC_CTL_PDN	BIT(5)
#define PMIC_AUD26M_DIV4_PDN	BIT(7)
#define PMIC_AUXADC_SEL_HW	BIT(3)
#define PMIC_AUXADC_CLK_HW	BIT(7)
#define PMIC_AUXADC_CLK_SEL	BIT(14)
#define PMIC_AUXADC_DECI_DELAY	GENMASK(15, 14)
#define PMIC_AUXADC_VREF_DIS	BIT(15)
#define MT6323_RTC_SPAR0		0x8030
#define PMIC_RTC_EXT_32K	BIT(6)
#define VPROC_SLEEP_850MV	0x18

/* Leave GPT1 (clock event), GPT2 (clock source) and LK's GPT4 alone. */
#define GPT_IRQ_ENABLE		0x00
#define GPT_IRQ_STATUS		0x04
#define GPT_IRQ_ACK		0x08
#define GPT3_IRQ		BIT(2)
#define GPT3_CTRL		0x30
#define GPT3_CLK		0x34
#define GPT3_COUNT		0x38
#define GPT3_COMPARE		0x3c
#define GPT_ENABLE		BIT(0)
#define GPT_CLEAR		BIT(1)
#define GPT_RTC_CLOCK		BIT(4)
#define GPT_RTC_HZ		32768
#define GPT_RESUME_TEST_MS	8000

#define TRACE_STAGE		0x00
#define TRACE_MODE		0x04
#define TRACE_WAKE		0x08
#define TRACE_GPT_IRQ		0x0c
#define TRACE_PM_PROGRESS	0x10
#define TRACE_DEVICE_VALID	0x14
#define TRACE_DEVICE_MAGIC	0x5a657200
#define TRACE_DSI_VALID		0x18
#define TRACE_DSI_MAGIC		0x5a6572d5
#define TRACE_TIMER_VALID	0x1c
#define TRACE_TIMER_MAGIC	0x5a6572c7
#define TRACE_TIMER_DELTA	0x20
#define TRACE_TIMER_CTRL	0x24
#define TRACE_TIMER_ENABLE	0x28
#define TRACE_TIMER_PENDING	0x2c
#define TRACE_TIMER_HIGHEST	0x30
#define TRACE_EARLY_DEVICES	0x40
#define TRACE_DEVICE_SLOTS	16
#define TRACE_DEVICE_NAME_LEN	64
#define TRACE_DSI_STEP		(TRACE_EARLY_DEVICES + TRACE_DEVICE_SLOTS * TRACE_DEVICE_NAME_LEN)
#define TRACE_SIZE		(TRACE_DSI_STEP + TRACE_DEVICE_NAME_LEN)

enum mt6572_resume_phase {
	MT6572_RESUME_SYSCORE,
	MT6572_RESUME_CPU,
	MT6572_RESUME_NOIRQ,
	MT6572_RESUME_EARLY,
	MT6572_RESUME_DEVICES,
	MT6572_RESUME_COMPLETE,
	MT6572_RESUME_CONSOLE,
	MT6572_RESUME_EXIT,
};

#define TRACE_EARLY_STARTED	(2 * MT6572_RESUME_EARLY + 1)

static const char * const mt6572_resume_phases[] = {
	[MT6572_RESUME_SYSCORE] = "syscore_resume",
	[MT6572_RESUME_CPU] = "CPU_ON",
	[MT6572_RESUME_NOIRQ] = "dpm_resume_noirq",
	[MT6572_RESUME_EARLY] = "dpm_resume_early",
	[MT6572_RESUME_DEVICES] = "dpm_resume",
	[MT6572_RESUME_COMPLETE] = "dpm_complete",
	[MT6572_RESUME_CONSOLE] = "console_resume_all",
	[MT6572_RESUME_EXIT] = "suspend_enter",
};

static unsigned int gpt_timeout_ms;
module_param(gpt_timeout_ms, uint, 0644);
MODULE_PARM_DESC(gpt_timeout_ms, "Optional wake guard in milliseconds (0 or 100-120000)");

enum mt6572_cpu0_mode {
	MT6572_CPU0_RETENTION,
	MT6572_CPU0_TEST,
	MT6572_CPU0_POWER_DOWN,
	MT6572_CPU0_TEST_RESUME,
};

static unsigned int cpu0_mode = U32_MAX;
module_param(cpu0_mode, uint, 0600);
MODULE_PARM_DESC(cpu0_mode,
		 "CPU0 in deep suspend: 0 retain, 1 guarded power-down, 2 power down, 3 test resume");

static bool infra_power_down = true;
module_param(infra_power_down, bool, 0600);
MODULE_PARM_DESC(infra_power_down, "Allow INFRA and DDR PHY power-down on supported boards");

static bool pmic_sleep = true;
module_param(pmic_sleep, bool, 0600);
MODULE_PARM_DESC(pmic_sleep, "Enable MT6323 hardware buck sleep control on supported boards");

static bool pmic_ldo_sleep = true;
module_param(pmic_ldo_sleep, bool, 0600);
MODULE_PARM_DESC(pmic_ldo_sleep, "Enable MT6323 LDO and oscillator hardware sleep control");

struct mt6572_pmic_sleep_reg {
	u16 reg, mask, val;
};

/* MT6323 BSP sleep-bank source, transition timing and VPROC retention voltage. */
static const struct mt6572_pmic_sleep_reg mt6572_pmic_buck_sleep_regs[] = {
	{ MT6323_VPROC_CON3, BUCK_SLEEP_SOURCE, FIELD_PREP_CONST(BUCK_SLEEP_SOURCE, 2) },
	{ MT6323_VPROC_CON8, BUCK_FALL_RATE | BUCK_FALL_ENABLE | BUCK_RISE_ENABLE,
	  0x17 | BUCK_FALL_ENABLE | BUCK_RISE_ENABLE },
	{ MT6323_VPROC_CON11, BUCK_VOSEL, VPROC_SLEEP_850MV },
	{ MT6323_VPROC_CON18, BUCK_TRANS_DELAY | BUCK_SLEEP_ENABLE,
	  3 | BUCK_SLEEP_ENABLE },
	{ MT6323_VSYS_CON3, GENMASK(1, 0) | BUCK_SLEEP_SOURCE,
	  3 | FIELD_PREP_CONST(BUCK_SLEEP_SOURCE, 2) },
	{ MT6323_VSYS_CON8, BUCK_FALL_RATE | BUCK_RISE_RATE | BUCK_RISE_ENABLE,
	  0x23 | FIELD_PREP_CONST(BUCK_RISE_RATE, 0x11) | BUCK_RISE_ENABLE },
	{ MT6323_VSYS_CON18, BUCK_TRANS_DELAY | BUCK_TRANS_ENABLE | BUCK_SLEEP_ENABLE,
	  3 | FIELD_PREP_CONST(BUCK_TRANS_ENABLE, 1) | BUCK_SLEEP_ENABLE },
	{ MT6323_VSYS_CON5, BUCK_HW_VOSEL, BUCK_HW_VOSEL },
	{ MT6323_VPROC_CON5, BUCK_HW_VOSEL, BUCK_HW_VOSEL },
	{ MT6323_TOP_CKCON0, PMIC_SRCLKEN_HW, PMIC_SRCLKEN_HW },
};

/* BSP clock and LDO suspend policy, with the 32 kHz driver kept available. */
static const struct mt6572_pmic_sleep_reg mt6572_pmic_ldo_sleep_regs[] = {
	{ MT6323_ANALDO_CON2, PMIC_LDO_LP_HW, PMIC_LDO_LP_HW },  /* VA */
	{ MT6323_DIGLDO_CON0, PMIC_LDO_LP_HW, PMIC_LDO_LP_HW },  /* VIO28 */
	{ MT6323_DIGLDO_CON2, PMIC_LDO_LP_HW, PMIC_LDO_LP_HW },  /* VUSB */
	{ MT6323_DIGLDO_CON3, PMIC_LDO_LP_HW, PMIC_LDO_LP_HW },  /* VMC */
	{ MT6323_DIGLDO_CON5, PMIC_LDO_LP_HW, PMIC_LDO_LP_HW },  /* VMCH */
	{ MT6323_DIGLDO_CON6, PMIC_LDO_LP_HW, PMIC_LDO_LP_HW },  /* VEMC */
	{ MT6323_DIGLDO_CON13, PMIC_LDO_LP_HW, PMIC_LDO_LP_HW }, /* VSIM1 */
	{ MT6323_DIGLDO_CON14, PMIC_LDO_LP_HW, PMIC_LDO_LP_HW }, /* VSIM2 */
	{ MT6323_DIGLDO_CON47, PMIC_LDO_LP_HW, PMIC_LDO_LP_HW }, /* VM */
	{ MT6323_DIGLDO_CON49, PMIC_LDO_LP_HW, PMIC_LDO_LP_HW }, /* VIO18 */
	{ MT6323_TOP_CKPDN0, PMIC_CLKSQ_AUX_EN | PMIC_RTC_75K_PDN |
	  PMIC_DRV_32K_PDN | PMIC_BUCK_32K_PDN,
	  PMIC_CLKSQ_AUX_EN | PMIC_RTC_75K_PDN | PMIC_BUCK_32K_PDN },
	{ MT6323_TOP_CKPDN1, PMIC_EFUSE_CK_PDN | PMIC_AUXADC_WAKE_PDN,
	  PMIC_EFUSE_CK_PDN },
	{ MT6323_TOP_CKPDN2, PMIC_AUXADC_SDM_PDN | PMIC_AUXADC_CTL_PDN |
	  PMIC_AUD26M_DIV4_PDN, PMIC_AUXADC_CTL_PDN },
	{ MT6323_TOP_CKCON1, PMIC_AUXADC_CLK_SEL, 0 },
	{ MT6323_AUXADC_CON19, PMIC_AUXADC_DECI_DELAY,
	  FIELD_PREP_CONST(PMIC_AUXADC_DECI_DELAY, 1) },
	{ MT6323_AUXADC_CON26, PMIC_AUXADC_VREF_DIS, PMIC_AUXADC_VREF_DIS },
	{ MT6323_TOP_CKCON0, PMIC_OSC_HW | PMIC_AUXADC_SEL_HW | PMIC_AUXADC_CLK_HW,
	  PMIC_OSC_HW | PMIC_AUXADC_SEL_HW | PMIC_AUXADC_CLK_HW },
};

/* Keep the oscillator powered on boards using the internal RTC clock. */
static const struct mt6572_pmic_sleep_reg mt6572_pmic_vtcxo_sleep_reg = {
	MT6323_ANALDO_CON1, PMIC_LDO_LP_HW, PMIC_LDO_LP_HW,
};

static const struct mt6572_pmic_sleep_reg *mt6572_pmic_sleep_reg(unsigned int i)
{
	if (i < ARRAY_SIZE(mt6572_pmic_buck_sleep_regs))
		return &mt6572_pmic_buck_sleep_regs[i];
	i -= ARRAY_SIZE(mt6572_pmic_buck_sleep_regs);
	if (i < ARRAY_SIZE(mt6572_pmic_ldo_sleep_regs))
		return &mt6572_pmic_ldo_sleep_regs[i];
	return &mt6572_pmic_vtcxo_sleep_reg;
}

static const u16 pcm_vectors[] = {
	0x340, 0x344, 0x348, 0x34c, 0x3d0, 0x3d4, 0x3d8, 0x3dc,
};

/* The BSP firmware enables the four vectors when it reaches WFI. */
#define PCM_VECTOR(id, pc)	((id) | BIT(5) | ((pc) << 16))
static const u32 suspend_vectors[ARRAY_SIZE(pcm_vectors)] = {
	PCM_VECTOR(11, 0),	/* 26 MHz wake */
	PCM_VECTOR(12, 33),	/* 26 MHz sleep */
	PCM_VECTOR(30, 61),	/* AP clock wake */
	PCM_VECTOR(31, 113),	/* AP clock sleep */
};

static const u16 saved_regs[] = {
	SPM_POWER_ON_VAL1, SPM_CLK_SETTLE,
	SPM_PCM_CON0, SPM_PCM_CON1, SPM_PCM_IM_PTR, SPM_PCM_IM_LEN,
	SPM_PCM_DATA_INI, SPM_PCM_PAUSE_MASK, SPM_PCM_TIMER, SPM_CLK_CON,
	SPM_APMCU_PWRCTL, SPM_AP_STANDBY, SPM_WAKE_MASK, SPM_ISR_MASK,
	SPM_PCM_SRC_REQ, SPM_CORE0_WFI_SEL, SPM_CORE1_WFI_SEL,
};

struct mt6572_spm {
	void __iomem *base;
	void __iomem *gic_dist;
	void __iomem *gic_cpu;
	void __iomem *gpt;
	void __iomem *sramrom;
	void __iomem *mcusys;
	void __iomem *wdt;
	void __iomem *trace;
	bool infra_pdn_supported;
	bool trace_resume_active;
	bool wdt_guard_active;
	u32 wdt_saved_mode, wdt_saved_length;
	raw_spinlock_t trace_lock;
	const struct device *trace_devices[TRACE_DEVICE_SLOTS];
	unsigned int nr_gic_banks;
	unsigned int spm_hwirq;
	unsigned int eint_hwirq;
	unsigned int gpt_hwirq;
	struct device *dev;
	dma_addr_t pcm_dma;
	struct regmap *pmic;
	unsigned int pmic_saved[ARRAY_SIZE(mt6572_pmic_buck_sleep_regs) +
				ARRAY_SIZE(mt6572_pmic_ldo_sleep_regs) + 1];
	unsigned int pmic_applied;
	unsigned int vproc_on, vsys_on;
};

static struct mt6572_spm *system_spm;
u32 mt6572_suspend_trace_phys;

static void mt6572_trace_stage(void __iomem *trace, u32 stage)
{
	if (trace) {
		writel(stage, trace + TRACE_STAGE);
		dsb(sy);
	}
}

static void mt6572_trace_begin(void __iomem *trace, unsigned int mode)
{
	if (!trace)
		return;

	writel(mode, trace + TRACE_MODE);
	writel(0, trace + TRACE_WAKE);
	writel(0, trace + TRACE_GPT_IRQ);
	writel(0, trace + TRACE_PM_PROGRESS);
	writel(0, trace + TRACE_DSI_VALID);
	writel(0, trace + TRACE_TIMER_VALID);
	memset_io(trace + TRACE_EARLY_DEVICES, 0, TRACE_SIZE - TRACE_EARLY_DEVICES);
	writel(TRACE_DEVICE_MAGIC, trace + TRACE_DEVICE_VALID);
	mt6572_trace_stage(trace, MT6572_TRACE_PREPARE);
}

static void mt6572_trace_pm_resume(void *data, const char *action, int val, bool start)
{
	struct mt6572_spm *spm = data;
	char name[TRACE_DEVICE_NAME_LEN];
	unsigned int phase;

	if (!READ_ONCE(spm->trace_resume_active))
		return;
	if (start && !strncmp(action, "mt6572_dsi_", 11)) {
		strscpy_pad(name, action);
		memcpy_toio(spm->trace + TRACE_DSI_STEP, name, sizeof(name));
		writel(TRACE_DSI_MAGIC, spm->trace + TRACE_DSI_VALID);
		dsb(sy);
		return;
	}

	for (phase = 0; phase < ARRAY_SIZE(mt6572_resume_phases); phase++) {
		if (strcmp(action, mt6572_resume_phases[phase]))
			continue;
		writel(2 * phase + (start ? 1 : 2), spm->trace + TRACE_PM_PROGRESS);
		dsb(sy);
		if (!start && phase == MT6572_RESUME_EXIT)
			WRITE_ONCE(spm->trace_resume_active, false);
		return;
	}
}

static void __iomem *mt6572_trace_device_name(struct mt6572_spm *spm, unsigned int slot)
{
	return spm->trace + TRACE_EARLY_DEVICES + slot * TRACE_DEVICE_NAME_LEN;
}

static void mt6572_trace_device_start(void *data, struct device *dev, const char *ops, int event)
{
	struct mt6572_spm *spm = data;
	char name[TRACE_DEVICE_NAME_LEN];
	unsigned long flags;
	unsigned int slot;

	if (!READ_ONCE(spm->trace_resume_active) || event != PM_EVENT_RESUME || !ops ||
	    strncmp(ops, "early ", 6))
		return;

	strscpy_pad(name, dev_name(dev));
	raw_spin_lock_irqsave(&spm->trace_lock, flags);
	for (slot = 0; slot < TRACE_DEVICE_SLOTS; slot++) {
		if (spm->trace_devices[slot])
			continue;
		spm->trace_devices[slot] = dev;
		memcpy_toio(mt6572_trace_device_name(spm, slot), name, sizeof(name));
		dsb(sy);
		break;
	}
	raw_spin_unlock_irqrestore(&spm->trace_lock, flags);
}

static void mt6572_trace_device_end(void *data, struct device *dev, int error)
{
	struct mt6572_spm *spm = data;
	unsigned long flags;
	unsigned int slot;

	if (!READ_ONCE(spm->trace_resume_active))
		return;

	raw_spin_lock_irqsave(&spm->trace_lock, flags);
	for (slot = 0; slot < TRACE_DEVICE_SLOTS; slot++) {
		if (spm->trace_devices[slot] != dev)
			continue;
		writeb(0, mt6572_trace_device_name(spm, slot));
		dsb(sy);
		spm->trace_devices[slot] = NULL;
		break;
	}
	raw_spin_unlock_irqrestore(&spm->trace_lock, flags);
}

static int mt6572_pcm_reset(void __iomem *base)
{
	u32 val;

	writel(PCM_KEY | PCM_RESET, base + SPM_PCM_CON0);
	writel(PCM_KEY, base + SPM_PCM_CON0);
	return readl_poll_timeout_atomic(base + SPM_PCM_FSM, val,
					 val == PCM_FSM_IDLE, 1, 1000);
}

static void mt6572_pcm_seed(void __iomem *base, unsigned int reg, u32 sync)
{
	writel(readl(base + reg), base + SPM_PCM_DATA_INI);
	writel(sync, base + SPM_PCM_PWR_IO_EN);
	writel(0, base + SPM_PCM_PWR_IO_EN);
}

static int mt6572_pcm_prepare(struct mt6572_spm *spm, bool gpt_guard,
			      bool cpu0_pdn, bool infra_pdn)
{
	void __iomem *base = spm->base;
	u32 val;
	int i, ret;

	ret = mt6572_pcm_reset(base);
	if (ret)
		return ret;

	writel(PCM_KEY | PCM_IM_SLEEP_DVS, base + SPM_PCM_CON0);
	writel(PCM_KEY | PCM_MIF_APBEN | PCM_IM_NONRP_EN, base + SPM_PCM_CON1);
	writel(lower_32_bits(spm->pcm_dma), base + SPM_PCM_IM_PTR);
	writel(ARRAY_SIZE(mt6572_suspend_pcm), base + SPM_PCM_IM_LEN);
	dma_wmb();
	writel(PCM_KEY | PCM_IM_SLEEP_DVS | PCM_IM_KICK, base + SPM_PCM_CON0);
	writel(PCM_KEY | PCM_IM_SLEEP_DVS, base + SPM_PCM_CON0);
	ret = readl_poll_timeout_atomic(base + SPM_PCM_FSM, val,
			(val & PCM_IM_STATE_MASK) == PCM_IM_READY, 1, 1000);
	if (ret)
		return ret;

	/* Let the UART drain before handing the clock request pins to PCM. */
	val = readl(base + SPM_POWER_ON_VAL1);
	writel(val | PCM_UART_OFF_REQ, base + SPM_POWER_ON_VAL1);
	ret = readl_poll_timeout_atomic(base + SPM_PCM_R13, val,
					val & PCM_UART_OFF_ACK, 10, 1000);
	if (ret)
		return ret;

	mt6572_pcm_seed(base, SPM_POWER_ON_VAL0, PCM_R0_SYNC);
	mt6572_pcm_seed(base, SPM_POWER_ON_VAL1, PCM_R7_SYNC);
	writel(0, base + SPM_PCM_DATA_INI);
	for (i = 0; i < ARRAY_SIZE(pcm_vectors); i++)
		writel(suspend_vectors[i], base + pcm_vectors[i]);

	/* The BSP PCM sequences INFRA and DDR PHY together and retains DRAM. */
	val = readl(base + SPM_CLK_CON);
	val &= ~(CLK_DISABLE_DORM_PWR | CLK_DISABLE_INFRA_PWR);
	val |= CLK_LOCK_INFRA_DCM | CLK_SRCLKENA_MASK | CLK_CXO32K_REMOVE_MD |
	       CLK_SETTLE_FROM_MD;
	if (!infra_pdn)
		val |= CLK_DISABLE_INFRA_PWR;
	if (!cpu0_pdn)
		val |= CLK_DISABLE_DORM_PWR;
	writel(val, base + SPM_CLK_CON);
	if ((readl(base + SPM_CLK_CON) ^ val) &
	    (CLK_DISABLE_DORM_PWR | CLK_DISABLE_INFRA_PWR))
		return -EIO;
	writel(CLK_SETTLE_TICKS, base + SPM_CLK_SETTLE);
	writel(0, base + SPM_PCM_SRC_REQ);
	writel(0xff, base + SPM_APMCU_PWRCTL);
	/* DISP and MFG request inputs use active-low masks. */
	writel(STANDBY_MD_CONN_REQ | STANDBY_SCU_L2_WFI | STANDBY_WFI_AND,
	       base + SPM_AP_STANDBY);
	writel(1, base + SPM_CORE0_WFI_SEL);
	writel(0, base + SPM_CORE1_WFI_SEL);
	writel(U32_MAX, base + SPM_PCM_PAUSE_MASK);
	/* BSP uses an RTC-clocked GPT for the wake deadline on 32 kHz-less boards. */
	writel(U32_MAX, base + SPM_PCM_TIMER);
	writel(PCM_KEY | PCM_MIF_APBEN | PCM_IM_NONRP_EN | PCM_TIMER_EN,
	       base + SPM_PCM_CON1);
	val = SPM_WAKE_SOURCES;
	if (gpt_guard)
		val |= SPM_WAKE_GPT;
	writel(~val, base + SPM_WAKE_MASK);
	writel(BIT(9), base + SPM_ISR_MASK);
	return 0;
}

/*
 * PMIC, GPT and PCM can all wake the retained CPU. Temporarily unmask
 * GPT in case the clock event driver left its shared interrupt masked.
 */
static void mt6572_spm_mask_gic(struct mt6572_spm *spm, u32 *saved, bool gpt_guard)
{
	void __iomem *dist = spm->gic_dist;
	unsigned int i;

	for (i = 0; i < spm->nr_gic_banks; i++) {
		u32 keep = 0;

		if (i == spm->spm_hwirq / 32)
			keep |= BIT(spm->spm_hwirq % 32);
		if (i == spm->eint_hwirq / 32)
			keep |= BIT(spm->eint_hwirq % 32);
		if (gpt_guard && i == spm->gpt_hwirq / 32)
			keep |= BIT(spm->gpt_hwirq % 32);

		saved[i] = readl_relaxed(dist + GIC_DIST_ENABLE_SET + i * 4);
		writel_relaxed(saved[i] & ~keep, dist + GIC_DIST_ENABLE_CLEAR + i * 4);
	}
	if (gpt_guard)
		writel_relaxed(BIT(spm->gpt_hwirq % 32),
			       dist + GIC_DIST_ENABLE_SET + 4 * (spm->gpt_hwirq / 32));
	readl(dist + GIC_DIST_CTRL);
}

static void mt6572_spm_restore_gic(struct mt6572_spm *spm, const u32 *saved)
{
	void __iomem *dist = spm->gic_dist;
	unsigned int i, bank = spm->gpt_hwirq / 32;
	u32 gpt_mask = BIT(spm->gpt_hwirq % 32);

	if (!(saved[bank] & gpt_mask))
		writel_relaxed(gpt_mask, dist + GIC_DIST_ENABLE_CLEAR + 4 * bank);
	for (i = 0; i < spm->nr_gic_banks; i++)
		writel_relaxed(saved[i], dist + GIC_DIST_ENABLE_SET + i * 4);
	readl(dist + GIC_DIST_CTRL);
}

struct mt6572_gic_state {
	u32 dist_ctrl, cpu_ctrl, primask, binpoint, alias_binpoint, group;
	u32 private_prio[8];
};

static void mt6572_gic_save_context(struct mt6572_spm *spm, struct mt6572_gic_state *ctx)
{
	unsigned int i;

	ctx->dist_ctrl = readl_relaxed(spm->gic_dist + GIC_DIST_CTRL);
	ctx->cpu_ctrl = readl_relaxed(spm->gic_cpu + GIC_CPU_CTRL);
	ctx->primask = readl_relaxed(spm->gic_cpu + GIC_CPU_PRIMASK);
	ctx->binpoint = readl_relaxed(spm->gic_cpu + GIC_CPU_BINPOINT);
	ctx->alias_binpoint = readl_relaxed(spm->gic_cpu + GIC_CPU_ALIAS_BINPOINT);
	ctx->group = readl_relaxed(spm->gic_dist + GIC_DIST_IGROUP);
	for (i = 0; i < ARRAY_SIZE(ctx->private_prio); i++)
		ctx->private_prio[i] = readl_relaxed(spm->gic_dist + GIC_DIST_PRI + 4 * i);
}

static void mt6572_gic_restore_context(struct mt6572_spm *spm, const struct mt6572_gic_state *ctx)
{
	unsigned int i;

	/* Restore the firmware's routing and priority policy after the GIC notifier. */
	writel_relaxed(0, spm->gic_cpu + GIC_CPU_CTRL);
	if (ctx->group != readl_relaxed(spm->gic_dist + GIC_DIST_IGROUP))
		writel_relaxed(ctx->group, spm->gic_dist + GIC_DIST_IGROUP);
	for (i = 0; i < ARRAY_SIZE(ctx->private_prio); i++)
		writel_relaxed(ctx->private_prio[i], spm->gic_dist + GIC_DIST_PRI + 4 * i);
	writel_relaxed(ctx->primask, spm->gic_cpu + GIC_CPU_PRIMASK);
	writel_relaxed(ctx->alias_binpoint, spm->gic_cpu + GIC_CPU_ALIAS_BINPOINT);
	writel_relaxed(ctx->binpoint, spm->gic_cpu + GIC_CPU_BINPOINT);
	writel_relaxed(ctx->dist_ctrl, spm->gic_dist + GIC_DIST_CTRL);
	writel(ctx->cpu_ctrl, spm->gic_cpu + GIC_CPU_CTRL);
	dsb(sy);
}

static void mt6572_test_resume_timer(struct mt6572_spm *spm)
{
	const u32 ppi = BIT(MT6572_PHYS_TIMER_PPI);
	u32 ctrl, test_ctrl, active, enable, pending = 0, highest, i;
	u64 before, saved_cval;
	int ret;

	enable = readl(spm->gic_dist + GIC_DIST_ENABLE_SET);
	active = readl(spm->gic_dist + GIC_DIST_ACTIVE_SET);
	ctrl = arch_timer_reg_read_cp15(ARCH_TIMER_PHYS_ACCESS, ARCH_TIMER_REG_CTRL);
	asm volatile("mrrc p15, 2, %Q0, %R0, c14" : "=r" (saved_cval));
	/* IRQs remain masked at the CPU. Observe the pending PPI without acknowledging it. */
	arch_timer_reg_write_cp15(ARCH_TIMER_PHYS_ACCESS, ARCH_TIMER_REG_CTRL, 0);
	before = __arch_counter_get_cntpct();
	arch_timer_reg_write_cp15(ARCH_TIMER_PHYS_ACCESS, ARCH_TIMER_REG_CVAL,
				 before + TIMER_TEST_TICKS);
	arch_timer_reg_write_cp15(ARCH_TIMER_PHYS_ACCESS, ARCH_TIMER_REG_CTRL,
				 ARCH_TIMER_CTRL_ENABLE);
	for (i = 0; i < TIMER_TEST_LOOPS; i++) {
		pending = readl_relaxed(spm->gic_dist + GIC_DIST_PENDING_SET);
		if (pending & ppi)
			break;
		cpu_relax();
	}
	highest = readl(spm->gic_cpu + GIC_CPU_HIGHPRI) & GICC_IAR_INT_ID_MASK;
	test_ctrl = arch_timer_reg_read_cp15(ARCH_TIMER_PHYS_ACCESS, ARCH_TIMER_REG_CTRL);
	ret = (enable & ppi) && !(active & ppi) && (pending & ppi) &&
		(test_ctrl & ARCH_TIMER_CTRL_IT_STAT) ? 0 : -EIO;
	if (spm->trace) {
		writel(lower_32_bits(__arch_counter_get_cntpct() - before),
		       spm->trace + TRACE_TIMER_DELTA);
		writel(test_ctrl, spm->trace + TRACE_TIMER_CTRL);
		writel(enable, spm->trace + TRACE_TIMER_ENABLE);
		writel(pending, spm->trace + TRACE_TIMER_PENDING);
		writel(highest, spm->trace + TRACE_TIMER_HIGHEST);
		writel(TRACE_TIMER_MAGIC, spm->trace + TRACE_TIMER_VALID);
	}
	arch_timer_reg_write_cp15(ARCH_TIMER_PHYS_ACCESS, ARCH_TIMER_REG_CTRL, 0);
	arch_timer_reg_write_cp15(ARCH_TIMER_PHYS_ACCESS, ARCH_TIMER_REG_CVAL, saved_cval);
	arch_timer_reg_write_cp15(ARCH_TIMER_PHYS_ACCESS, ARCH_TIMER_REG_CTRL, ctrl & 3);
	dev_info(spm->dev, "CPU0 resume timer: enable=%#x active=%#x pending=%#x highest=%u ret=%d\n",
		 enable, active, pending, highest, ret);
}

static bool mt6572_spm_eint_pending(struct mt6572_spm *spm)
{
	unsigned int hwirq = spm->eint_hwirq;

	return readl(spm->gic_dist + GIC_DIST_PENDING_SET + 4 * (hwirq / 32)) &
	       BIT(hwirq % 32);
}

struct mt6572_gpt_state {
	u32 ctrl, clk, compare, irq_enable;
};

static int mt6572_gpt_arm(void __iomem *gpt, struct mt6572_gpt_state *saved,
			  unsigned int ms)
{
	if (ms < 100 || ms > 120000)
		return -EINVAL;
	saved->ctrl = readl(gpt + GPT3_CTRL);
	saved->irq_enable = readl(gpt + GPT_IRQ_ENABLE);
	if ((saved->ctrl & GPT_ENABLE) || (saved->irq_enable & GPT3_IRQ) ||
	    (readl(gpt + GPT_IRQ_STATUS) & GPT3_IRQ))
		return -EBUSY;
	saved->clk = readl(gpt + GPT3_CLK);
	saved->compare = readl(gpt + GPT3_COMPARE);

	writel(GPT_CLEAR, gpt + GPT3_CTRL);
	writel(GPT_RTC_CLOCK, gpt + GPT3_CLK);
	writel(DIV_ROUND_UP_ULL((u64)ms * GPT_RTC_HZ, 1000), gpt + GPT3_COMPARE);
	writel(GPT3_IRQ, gpt + GPT_IRQ_ACK);
	writel(saved->irq_enable | GPT3_IRQ, gpt + GPT_IRQ_ENABLE);
	writel(GPT_ENABLE | GPT_CLEAR, gpt + GPT3_CTRL);
	return 0;
}

static void mt6572_gpt_disarm(void __iomem *gpt, const struct mt6572_gpt_state *saved)
{
	writel(0, gpt + GPT3_CTRL);
	writel(saved->irq_enable, gpt + GPT_IRQ_ENABLE);
	writel(GPT3_IRQ, gpt + GPT_IRQ_ACK);
	writel(saved->clk, gpt + GPT3_CLK);
	writel(saved->compare, gpt + GPT3_COMPARE);
	writel(saved->ctrl, gpt + GPT3_CTRL);
	readl(gpt + GPT_IRQ_STATUS);
}

static void mt6572_pcm_idle(void __iomem *base)
{
	writel(PCM_POWER_IO, base + SPM_PCM_PWR_IO_EN);
	writel(PCM_KEY | PCM_IM_SLEEP_DVS | PCM_KICK, base + SPM_PCM_CON0);
	writel(PCM_KEY | PCM_IM_SLEEP_DVS, base + SPM_PCM_CON0);
	cpu_do_idle();
}

struct mt6572_cpu0_finisher {
	struct mt6572_spm *spm;
	void __iomem *trace;
	bool test_resume;
};

static int mt6572_cpu0_finish(unsigned long arg)
{
	struct mt6572_cpu0_finisher *finish = (void *)arg;
	struct mt6572_spm *spm = finish->spm;
	void __iomem *base = spm->base;
	u32 sctlr = get_cr(), actlr, status, wake;
	int ret;

	if (finish->test_resume) {
		mt6572_trace_stage(finish->trace, MT6572_TRACE_WFI);
		mt6572_pcm_idle(base);
		mt6572_trace_stage(finish->trace, MT6572_TRACE_WFI_RETURN);
		ret = readl_poll_timeout_atomic(base + SPM_ISR_STATUS, status,
						status & PCM_RETURN, 1, 2000);
		wake = readl(base + SPM_PCM_R12);
		if (finish->trace) {
			writel(wake, finish->trace + TRACE_WAKE);
			writel(readl(spm->gpt + GPT_IRQ_STATUS), finish->trace + TRACE_GPT_IRQ);
		}
		status = readl(base + SPM_PCM_EVENT_STA);
		if (ret || !(wake & SPM_WAKE_GPT) || !(status & PCM_EVENT_SLEEP) ||
		    (status & PCM_EVENT_ABORT))
			return 1;

		soft_restart(__pa_symbol(mt6572_cpu0_resume));
		return -EIO;
	}

	asm volatile("mrc p15, 0, %0, c1, c0, 1" : "=r" (actlr) : : "memory");
	v7_exit_coherency_flush(all);
	mt6572_trace_stage(finish->trace, MT6572_TRACE_WFI);
	mt6572_pcm_idle(base);

	/* A pending interrupt may return from WFI without a power cycle. */
	set_auxcr(actlr);
	dsb(sy);
	set_cr(sctlr);
	mt6572_trace_stage(finish->trace, MT6572_TRACE_WFI_RETURN);
	return 1;
}

static int mt6572_cpu0_suspend(struct mt6572_spm *spm, bool test, bool test_resume,
			       bool gpt_guard, bool infra_pdn, u32 *gic_saved,
			       bool *gic_masked, bool *resumed)
{
	struct mt6572_cpu0_finisher finish = {
		.spm = spm,
		.trace = test ? spm->trace : NULL,
		.test_resume = test_resume,
	};
	struct mt6572_gic_state gic_ctx;
	u32 banked[MTK_CA7_BANKED_REGS];
	u32 boot_cfg, boot_addr, cache_cfg, wdt_mode, timer_ctrl;
	unsigned long flags = arch_local_save_flags();
	u64 timer_cval;
	int ret;

	if (!spm->sramrom || !spm->mcusys || !spm->wdt || !spm->gic_cpu)
		return -ENODEV;

	/* The watchdog driver has already run its suspend callback. */
	wdt_mode = readl(spm->wdt + WDT_MODE);
	if (wdt_mode & WDT_MODE_EN)
		return -EBUSY;

	local_fiq_disable();
	mt6572_gic_save_context(spm, &gic_ctx);
	ret = cpu_pm_enter();
	if (ret)
		goto restore_fiq;
	ret = cpu_cluster_pm_enter();
	if (ret)
		goto exit_cpu_pm;
	/* CPU_PM must save the enabled timer PPI, before the PCM wake mask. */
	mt6572_spm_mask_gic(spm, gic_saved, gpt_guard);
	*gic_masked = true;

	boot_cfg = readl(spm->sramrom + BOOT_SLV_CFG);
	boot_addr = readl(spm->sramrom + BOOT_SLV_ADDR);
	cache_cfg = readl(spm->mcusys);
	timer_ctrl = arch_timer_reg_read_cp15(ARCH_TIMER_PHYS_ACCESS, ARCH_TIMER_REG_CTRL);
	asm volatile("mrrc p15, 2, %Q0, %R0, c14" : "=r" (timer_cval));
	arch_timer_reg_write_cp15(ARCH_TIMER_PHYS_ACCESS, ARCH_TIMER_REG_CTRL, 0);
	asm volatile("mrc p15, 1, %0, c9, c0, 2" : "=r" (mtk_ca7_saved_l2ctlr));
	mtk_ca7_save_banked(banked);

	/* Use the BSP SRAMROM entry and allow L2 invalidation on reset. */
	writel(cache_cfg & ~L2_NO_INVALIDATE, spm->mcusys);
	writel(BOOT_SLV_CFG_KEY | boot_cfg | BOOT_SLV_CFG_EN, spm->sramrom + BOOT_SLV_CFG);
	writel(test ? __pa_symbol(mt6572_cpu0_resume) : __pa_symbol(mtk_ca7_cpu_resume),
	       spm->sramrom + BOOT_SLV_ADDR);
	if (test) {
		spm->wdt_saved_mode = wdt_mode;
		spm->wdt_saved_length = readl(spm->wdt + WDT_LENGTH);
		writel((WDT_GUARD_SECONDS << 11) | WDT_LENGTH_KEY, spm->wdt + WDT_LENGTH);
		writel(WDT_MODE_KEY | (wdt_mode & ~(WDT_MODE_IRQ | WDT_MODE_DUAL)) |
		       WDT_MODE_EXRST_EN | WDT_MODE_EN,
		       spm->wdt + WDT_MODE);
		writel(WDT_RELOAD_KEY, spm->wdt + WDT_RELOAD);
		spm->wdt_guard_active = true;
	}
	mt6572_trace_stage(finish.trace, MT6572_TRACE_CONTEXT);
	dsb(sy);
	ret = cpu_suspend((unsigned long)&finish, mt6572_cpu0_finish);
	*resumed = !ret;

	if (test && infra_pdn && *resumed)
		dev_info(spm->dev, "INFRA wake: GIC distributor CTLR %#x -> %#x before restore\n",
			 gic_ctx.dist_ctrl, readl_relaxed(spm->gic_dist + GIC_DIST_CTRL));

	writel(boot_addr, spm->sramrom + BOOT_SLV_ADDR);
	writel(BOOT_SLV_CFG_KEY | boot_cfg, spm->sramrom + BOOT_SLV_CFG);
	writel(cache_cfg, spm->mcusys);
	dsb(sy);
	mtk_ca7_restore_banked(banked);
	arch_timer_reg_write_cp15(ARCH_TIMER_PHYS_ACCESS, ARCH_TIMER_REG_CVAL, timer_cval);
	arch_timer_reg_write_cp15(ARCH_TIMER_PHYS_ACCESS, ARCH_TIMER_REG_CTRL, timer_ctrl & 3);
	cpu_cluster_pm_exit();
exit_cpu_pm:
	cpu_pm_exit();
	mt6572_gic_restore_context(spm, &gic_ctx);
restore_fiq:
	if (!(flags & PSR_F_BIT))
		local_fiq_enable();
	return ret < 0 ? ret : 0;
}

static int mt6572_spm_enter(suspend_state_t state)
{
	struct mt6572_spm *spm = system_spm;
	void __iomem *base = spm->base;
	unsigned int guard_ms = READ_ONCE(gpt_timeout_ms);
	u32 saved[ARRAY_SIZE(saved_regs)], vectors[ARRAY_SIZE(pcm_vectors)];
	u32 gic_saved[GIC_MAX_BANKS];
	struct mt6572_gpt_state gpt_saved;
	u32 gpt_irq = 0, gpt_count = 0;
	u32 wake = 0, raw = 0, event = 0, ticks = 0, status, pc = 0, fsm = 0;
	unsigned int mode = READ_ONCE(cpu0_mode);
	bool test_resume = mode == MT6572_CPU0_TEST_RESUME;
	bool test = test_resume || mode == MT6572_CPU0_TEST;
	bool cpu0_pdn = mode == MT6572_CPU0_TEST || mode == MT6572_CPU0_POWER_DOWN;
	/* A live console requires the BSP's separate polled UART restore. */
	bool infra_pdn = cpu0_pdn && spm->infra_pdn_supported &&
			 READ_ONCE(console_suspend_enabled) && READ_ONCE(infra_power_down);
	bool cpu0_resumed = false;
	bool gic_masked = false;
	void __iomem *trace = test ? spm->trace : NULL;
	const char *resume_status = "retention";
	int i, ret, reset_ret;

	mt6572_trace_begin(trace, mode);
	if (test_resume && !guard_ms)
		guard_ms = GPT_RESUME_TEST_MS;

	if (state != PM_SUSPEND_MEM || num_online_cpus() != 1 ||
	    cpu_logical_map(smp_processor_id()))
		return -EINVAL;

	status = readl(base + SPM_PWR_STATUS) | readl(base + SPM_PWR_STATUS_2ND);
	if ((status & (SPM_MD1_ON | SPM_CPU1_ON)) ||
	    mt6572_spm_eint_pending(spm))
		return -EBUSY;

	if (readl(base + SPM_PCM_FSM) != PCM_FSM_IDLE ||
	    readl(base + SPM_PCM_PWR_IO_EN) || readl(base + SPM_CPU_WAKE) ||
	    (readl(base + SPM_ISR_STATUS) & PCM_RETURN))
		return -EBUSY;

	for (i = 0; i < ARRAY_SIZE(saved_regs); i++)
		saved[i] = readl(base + saved_regs[i]);
	for (i = 0; i < ARRAY_SIZE(pcm_vectors); i++)
		vectors[i] = readl(base + pcm_vectors[i]);

	writel(PCM_KEY | BIT(0), base + SPM_POWERON_CONFIG);
	ret = mt6572_pcm_prepare(spm, guard_ms != 0, cpu0_pdn, infra_pdn);
	if (ret)
		goto restore;
	dev_info(spm->dev, "PCM prepare: power=%#x cpu0_mode=%u infra_ddr_pdn=%u clk=%#x\n",
		 status, mode, infra_pdn, readl(base + SPM_CLK_CON));
	if (pm_wakeup_pending() || mt6572_spm_eint_pending(spm)) {
		ret = -EBUSY;
		goto restore;
	}

	if (guard_ms) {
		ret = mt6572_gpt_arm(spm->gpt, &gpt_saved, guard_ms);
		if (ret)
			goto restore;
	}

	if (cpu0_pdn || test_resume) {
		if (test)
			WRITE_ONCE(cpu0_mode, MT6572_CPU0_RETENTION);
		ret = mt6572_cpu0_suspend(spm, test, test_resume, guard_ms != 0,
					 infra_pdn, gic_saved, &gic_masked, &cpu0_resumed);
	} else {
		mt6572_spm_mask_gic(spm, gic_saved, guard_ms != 0);
		gic_masked = true;
		mt6572_pcm_idle(base);
	}
	if (ret)
		goto restore_gic;

	if (guard_ms) {
		gpt_count = readl(spm->gpt + GPT3_COUNT);
		gpt_irq = readl(spm->gpt + GPT_IRQ_STATUS);
	}
	ret = readl_poll_timeout_atomic(base + SPM_ISR_STATUS, status,
					status & PCM_RETURN, 1, 2000);
	if (ret) {
		/* An interrupt can release WFI while the PCM is still running. */
		writel(1, base + SPM_CPU_WAKE);
		ret = readl_poll_timeout_atomic(base + SPM_ISR_STATUS, status,
						status & PCM_RETURN, 1, 10000);
	}
	wake = readl(base + SPM_PCM_R12);
	raw = readl(base + SPM_ISR_RAW);
	event = readl(base + SPM_PCM_EVENT_STA);
	ticks = readl(base + SPM_PCM_TIMER_OUT);
	pc = readl(base + SPM_PCM_PC);
	fsm = readl(base + SPM_PCM_FSM);
restore_gic:
	if (guard_ms)
		mt6572_gpt_disarm(spm->gpt, &gpt_saved);
	if (gic_masked)
		mt6572_spm_restore_gic(spm, gic_saved);
	if (!ret && ((event & PCM_EVENT_ABORT) || !(event & PCM_EVENT_SLEEP)))
		ret = -EAGAIN;

restore:
	writel(0, base + SPM_PCM_PWR_IO_EN);
	writel(U32_MAX, base + SPM_WAKE_MASK);
	writel(0, base + SPM_CPU_WAKE);
	writel(PCM_RETURN, base + SPM_ISR_STATUS);
	reset_ret = mt6572_pcm_reset(base);
	for (i = 0; i < ARRAY_SIZE(pcm_vectors); i++)
		writel(vectors[i], base + pcm_vectors[i]);
	for (i = 0; i < ARRAY_SIZE(saved_regs); i++) {
		u32 val = saved[i];

		if (saved_regs[i] == SPM_PCM_CON0 || saved_regs[i] == SPM_PCM_CON1)
			val = (val & GENMASK(15, 0)) | PCM_KEY;
		writel(val, base + saved_regs[i]);
	}
	if (test && cpu0_resumed && !ret && !reset_ret)
		mt6572_test_resume_timer(spm);
	if (test_resume)
		resume_status = cpu0_resumed ? "CPU0 software resume" :
					      "CPU0 software resume failed";
	else if (cpu0_pdn)
		resume_status = cpu0_resumed ? "CPU0 restored after power-down" :
					      "CPU0 power-down not entered";
	dev_info(spm->dev,
		 "PCM %s: wake=%#x raw=%#x event=%#x ticks=%u GPT IRQ=%#x count=%u pc=%#x fsm=%#x ret=%d reset=%d\n",
		 resume_status,
		 wake, raw, event, ticks, gpt_irq, gpt_count, pc, fsm, ret, reset_ret);
	if (trace) {
		if (!ret && !reset_ret && cpu0_resumed) {
			writel(wake, trace + TRACE_WAKE);
			writel(gpt_irq, trace + TRACE_GPT_IRQ);
			mt6572_trace_stage(trace, MT6572_TRACE_RESTORED);
			WRITE_ONCE(spm->trace_resume_active, true);
		}
		dev_info(spm->dev, "CPU0 suspend trace: mode=%u stage=%#x wake=%#x GPT IRQ=%#x\n",
			 mode, readl(trace + TRACE_STAGE), readl(trace + TRACE_WAKE),
			 readl(trace + TRACE_GPT_IRQ));
	}
	return ret ?: reset_ret;
}

static int mt6572_pmic_check_run_voltage(struct mt6572_spm *spm)
{
	unsigned int vproc, vsys;
	int ret;

	ret = regmap_read(spm->pmic, MT6323_VPROC_CON10, &vproc);
	if (ret)
		return ret;
	ret = regmap_read(spm->pmic, MT6323_VSYS_CON10, &vsys);
	if (ret)
		return ret;
	if ((vproc & BUCK_VOSEL) != spm->vproc_on || (vsys & BUCK_VOSEL) != spm->vsys_on)
		return -EBUSY;
	return 0;
}

static int mt6572_pmic_restore(struct mt6572_spm *spm)
{
	int ret;

	while (spm->pmic_applied) {
		unsigned int i = spm->pmic_applied - 1;
		const struct mt6572_pmic_sleep_reg *setting = mt6572_pmic_sleep_reg(i);

		ret = regmap_update_bits(spm->pmic, setting->reg, setting->mask,
					 spm->pmic_saved[i]);
		if (ret)
			return ret;
		spm->pmic_applied--;
	}
	return mt6572_pmic_check_run_voltage(spm);
}

static bool mt6572_pmic_vtcxo_lp_supported(struct mt6572_spm *spm)
{
	unsigned int value;

	/* The BSP's RTC_SPAR0 records whether an external crystal is fitted. */
	if (regmap_read(spm->pmic, MT6323_RTC_SPAR0, &value) ||
	    (value & PMIC_RTC_EXT_32K))
		return false;
	if (regmap_read(spm->pmic, MT6323_ANALDO_CON1, &value))
		return false;

	return (value & (PMIC_VTCXO_ENABLE | PMIC_VTCXO_ON_CTRL)) ==
	       PMIC_VTCXO_ENABLE;
}

static int mt6572_spm_prepare_late(void)
{
	struct mt6572_spm *spm = system_spm;
	unsigned int mode = READ_ONCE(cpu0_mode);
	bool ldo_sleep = READ_ONCE(pmic_ldo_sleep);
	bool vtcxo_sleep = false;
	unsigned int count = ARRAY_SIZE(mt6572_pmic_buck_sleep_regs);
	unsigned int vsys_sleep, value;
	int ret, restore;

	if (!spm->pmic)
		return 0;
	if (spm->pmic_applied) {
		ret = mt6572_pmic_restore(spm);
		if (ret)
			return ret;
	}
	if (!READ_ONCE(pmic_sleep) ||
	    (mode != MT6572_CPU0_POWER_DOWN && mode != MT6572_CPU0_TEST))
		return 0;

	ret = regmap_read(spm->pmic, MT6323_VPROC_CON9, &spm->vproc_on);
	if (ret)
		return ret;
	ret = regmap_read(spm->pmic, MT6323_VSYS_CON9, &spm->vsys_on);
	if (ret)
		return ret;
	ret = regmap_read(spm->pmic, MT6323_VSYS_CON11, &vsys_sleep);
	if (ret)
		return ret;
	spm->vproc_on &= BUCK_VOSEL;
	spm->vsys_on &= BUCK_VOSEL;
	vsys_sleep &= BUCK_VOSEL;

	/* The hardware ON bank must reproduce the existing awake voltage. */
	ret = mt6572_pmic_check_run_voltage(spm);
	if (ret == -EBUSY || spm->vproc_on < VPROC_SLEEP_850MV || vsys_sleep > spm->vsys_on) {
		dev_warn_once(spm->dev, "MT6323 firmware voltage banks do not match suspend policy\n");
		return 0;
	}
	if (ret)
		return ret;

	if (ldo_sleep) {
		count += ARRAY_SIZE(mt6572_pmic_ldo_sleep_regs);
		vtcxo_sleep = mt6572_pmic_vtcxo_lp_supported(spm);
		if (vtcxo_sleep)
			count++;
	}
	for (unsigned int i = 0; i < count; i++) {
		const struct mt6572_pmic_sleep_reg *setting = mt6572_pmic_sleep_reg(i);

		ret = regmap_read(spm->pmic, setting->reg, &spm->pmic_saved[i]);
		if (ret)
			return ret;
	}
	for (unsigned int i = 0; i < count; i++) {
		const struct mt6572_pmic_sleep_reg *setting = mt6572_pmic_sleep_reg(i);

		spm->pmic_applied++;
		ret = regmap_update_bits(spm->pmic, setting->reg, setting->mask, setting->val);
		if (ret)
			goto rollback;
		ret = regmap_read(spm->pmic, setting->reg, &value);
		if (ret)
			goto rollback;
		if ((value & setting->mask) != setting->val) {
			dev_warn(spm->dev, "MT6323 sleep register %#x read back %#x\n",
				 setting->reg, value);
			ret = -EIO;
			goto rollback;
		}
	}
	ret = mt6572_pmic_check_run_voltage(spm);
	if (ret)
		goto rollback;

	dev_info_once(spm->dev, "MT6323 sleep banks armed: VPROC %#x/%#x, VSYS %#x/%#x\n",
		      spm->vproc_on, VPROC_SLEEP_850MV, spm->vsys_on, vsys_sleep);
	if (ldo_sleep)
		dev_info_once(spm->dev, "MT6323 LDO, oscillator and AUXADC sleep control armed\n");
	if (vtcxo_sleep)
		dev_info_once(spm->dev, "MT6323 VTCXO low-power mode armed\n");
	return 0;

rollback:
	restore = mt6572_pmic_restore(spm);
	if (restore)
		dev_err(spm->dev, "MT6323 voltage rollback failed: %pe\n", ERR_PTR(restore));
	return ret;
}

static void mt6572_spm_wake(void)
{
	struct mt6572_spm *spm = system_spm;
	int ret;

	if (!spm->pmic_applied)
		return;
	ret = mt6572_pmic_restore(spm);
	if (ret)
		dev_err(spm->dev, "MT6323 resume voltage restore failed: %pe\n", ERR_PTR(ret));
	else
		dev_info_once(spm->dev, "MT6323 awake voltage banks restored\n");
}

static void mt6572_spm_finish(void)
{
	struct mt6572_spm *spm = system_spm;

	mt6572_spm_wake();
	if (!spm->wdt_guard_active)
		return;
	/* Protect early device resume, then return the watchdog to its driver. */
	writel(WDT_MODE_KEY | spm->wdt_saved_mode, spm->wdt + WDT_MODE);
	writel(spm->wdt_saved_length | WDT_LENGTH_KEY, spm->wdt + WDT_LENGTH);
	spm->wdt_guard_active = false;
}

static const struct platform_suspend_ops mt6572_spm_ops = {
	.valid = suspend_valid_only_mem,
	.prepare_late = mt6572_spm_prepare_late,
	.enter = mt6572_spm_enter,
	.wake = mt6572_spm_wake,
	.finish = mt6572_spm_finish,
};

static irqreturn_t mt6572_spm_irq(int irq, void *data)
{
	struct mt6572_spm *spm = data;

	if (!(readl(spm->base + SPM_ISR_STATUS) & PCM_RETURN))
		return IRQ_NONE;
	writel(PCM_RETURN, spm->base + SPM_ISR_STATUS);
	return IRQ_HANDLED;
}

static int mt6572_spm_gic_hwirq(struct device_node *node, int irq)
{
	struct irq_data *data = irq_get_irq_data(irq);

	while (data && to_of_node(data->domain->fwnode) != node)
		data = data->parent_data;
	return data ? (int)data->hwirq : -EINVAL;
}

static int mt6572_spm_init_gic(struct mt6572_spm *spm, int irq, int eint, int gpt)
{
	struct device_node *node;
	struct resource res, cpu_res;
	int spm_hwirq, eint_hwirq, gpt_hwirq, ret;

	node = of_parse_phandle(spm->dev->of_node, "mediatek,gic", 0);
	if (!node)
		return -EINVAL;

	spm_hwirq = mt6572_spm_gic_hwirq(node, irq);
	eint_hwirq = mt6572_spm_gic_hwirq(node, eint);
	gpt_hwirq = mt6572_spm_gic_hwirq(node, gpt);
	ret = of_address_to_resource(node, 0, &res);
	if (!of_address_to_resource(node, 1, &cpu_res))
		spm->gic_cpu = devm_ioremap(spm->dev, cpu_res.start, resource_size(&cpu_res));
	of_node_put(node);
	if (ret)
		return ret;

	spm->gic_dist = devm_ioremap(spm->dev, res.start, resource_size(&res));
	if (!spm->gic_dist)
		return -ENOMEM;
	spm->nr_gic_banks = (readl(spm->gic_dist + GIC_DIST_CTR) & 0x1f) + 1;
	if (spm_hwirq < 32 || spm_hwirq >= spm->nr_gic_banks * 32 ||
	    eint_hwirq < 32 || eint_hwirq >= spm->nr_gic_banks * 32 ||
	    gpt_hwirq < 32 || gpt_hwirq >= spm->nr_gic_banks * 32)
		return -EINVAL;
	spm->spm_hwirq = spm_hwirq;
	spm->eint_hwirq = eint_hwirq;
	spm->gpt_hwirq = gpt_hwirq;
	return 0;
}

static void mt6572_spm_init_trace(struct mt6572_spm *spm)
{
	struct device *dev = spm->dev;
	struct resource res;
	char name[TRACE_DEVICE_NAME_LEN];
	unsigned int slot;
	u32 stage, progress;
	int ret;

	if (of_reserved_mem_region_to_resource(dev->of_node, 0, &res))
		return;
	if (resource_size(&res) < TRACE_SIZE || upper_32_bits(res.start))
		return;

	spm->trace = devm_ioremap(dev, res.start, TRACE_SIZE);
	if (!spm->trace)
		return;

	mt6572_suspend_trace_phys = lower_32_bits(res.start);
	sync_cache_w(&mt6572_suspend_trace_phys);
	stage = readl(spm->trace + TRACE_STAGE);
	if (stage >= MT6572_TRACE_PREPARE && stage <= MT6572_TRACE_RESTORED)
		dev_info(dev, "previous CPU0 suspend trace: mode=%u stage=%#x wake=%#x GPT IRQ=%#x\n",
			 readl(spm->trace + TRACE_MODE), stage, readl(spm->trace + TRACE_WAKE),
			 readl(spm->trace + TRACE_GPT_IRQ));
	progress = readl(spm->trace + TRACE_PM_PROGRESS);
	if (stage == MT6572_TRACE_RESTORED && progress &&
	    progress <= 2 * ARRAY_SIZE(mt6572_resume_phases))
		dev_info(dev, "previous CPU0 PM resume: %s %s\n",
			 mt6572_resume_phases[(progress - 1) / 2],
			 progress & 1 ? "started" : "finished");
	if (stage == MT6572_TRACE_RESTORED && progress == TRACE_EARLY_STARTED &&
	    readl(spm->trace + TRACE_DEVICE_VALID) == TRACE_DEVICE_MAGIC)
		for (slot = 0; slot < TRACE_DEVICE_SLOTS; slot++) {
			memcpy_fromio(name, mt6572_trace_device_name(spm, slot), sizeof(name));
			name[sizeof(name) - 1] = '\0';
			if (name[0])
				dev_info(dev, "previous CPU0 PM callback pending: %s\n", name);
		}
	if (stage == MT6572_TRACE_RESTORED &&
	    readl(spm->trace + TRACE_DSI_VALID) == TRACE_DSI_MAGIC) {
		memcpy_fromio(name, spm->trace + TRACE_DSI_STEP, sizeof(name));
		name[sizeof(name) - 1] = '\0';
		dev_info(dev, "previous CPU0 DSI resume: %s\n", name);
	}
	if (readl(spm->trace + TRACE_TIMER_VALID) == TRACE_TIMER_MAGIC)
		dev_info(dev, "previous CPU0 timer: count=%u control=%#x enable=%#x pending=%#x highest=%u\n",
			 readl(spm->trace + TRACE_TIMER_DELTA),
			 readl(spm->trace + TRACE_TIMER_CTRL),
			 readl(spm->trace + TRACE_TIMER_ENABLE),
			 readl(spm->trace + TRACE_TIMER_PENDING),
			 readl(spm->trace + TRACE_TIMER_HIGHEST));

	raw_spin_lock_init(&spm->trace_lock);
	ret = register_trace_suspend_resume(mt6572_trace_pm_resume, spm);
	if (ret) {
		dev_warn(dev, "failed to register CPU0 PM resume trace: %d\n", ret);
		return;
	}
	ret = register_trace_device_pm_callback_start(mt6572_trace_device_start, spm);
	if (ret) {
		dev_warn(dev, "failed to register CPU0 device PM trace: %d\n", ret);
		return;
	}
	ret = register_trace_device_pm_callback_end(mt6572_trace_device_end, spm);
	if (ret) {
		unregister_trace_device_pm_callback_start(mt6572_trace_device_start, spm);
		dev_warn(dev, "failed to register CPU0 device PM completion trace: %d\n", ret);
	}
}

static int mt6572_spm_get_pmic(struct mt6572_spm *spm)
{
	struct device_node *node;
	struct platform_device *pwrap;
	unsigned int id;
	int ret = 0;

	node = of_parse_phandle(spm->dev->of_node, "mediatek,pmic-wrap", 0);
	if (!node)
		return 0;
	pwrap = of_find_device_by_node(node);
	of_node_put(node);
	if (!pwrap)
		return -EPROBE_DEFER;

	spm->pmic = dev_get_regmap(&pwrap->dev, NULL);
	if (!spm->pmic) {
		ret = -EPROBE_DEFER;
		goto out;
	}
	ret = regmap_read(spm->pmic, MT6323_CID, &id);
	if (ret)
		goto out;
	if ((id & 0xff) != 0x23) {
		ret = -ENODEV;
		goto out;
	}
	if (!device_link_add(spm->dev, &pwrap->dev, DL_FLAG_AUTOREMOVE_CONSUMER))
		ret = -EINVAL;
out:
	put_device(&pwrap->dev);
	return ret;
}

static int mt6572_spm_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt6572_spm *spm;
	struct resource *res, gpt_res;
	struct device_node *timer;
	struct clk *clk;
	void *pcm;
	int irq, eint, gpt_irq, ret;

	if (system_spm)
		return -EBUSY;

	spm = devm_kzalloc(dev, sizeof(*spm), GFP_KERNEL);
	if (!spm)
		return -ENOMEM;

	res = platform_get_resource(to_platform_device(dev->parent),
				    IORESOURCE_MEM, 0);
	if (!res || resource_size(res) < SPM_CORE1_WFI_SEL + sizeof(u32))
		return -EINVAL;

	/* The SCPSYS parent owns the resource and the MTCMOS registers. */
	spm->base = devm_ioremap(dev, res->start, resource_size(res));
	if (!spm->base)
		return -ENOMEM;
	spm->dev = dev;
	spm->sramrom = devm_ioremap(dev, MT6572_SRAMROM, 8);
	spm->mcusys = devm_ioremap(dev, MT6572_MCUSYS, 4);
	spm->wdt = devm_ioremap(dev, MT6572_WATCHDOG, 12);
	spm->infra_pdn_supported = of_property_read_bool(dev->of_node,
							"mediatek,infra-power-down");
	ret = mt6572_spm_get_pmic(spm);
	if (ret)
		return dev_err_probe(dev, ret, "MT6323 sleep control unavailable\n");

	clk = devm_clk_get_enabled(dev, "spm");
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk), "SPM clock unavailable\n");
	clk = devm_clk_get_enabled(dev, "memslp-dlyer");
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk), "memory delay clock unavailable\n");

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;
	pcm = dmam_alloc_coherent(dev, sizeof(mt6572_suspend_pcm),
				 &spm->pcm_dma, GFP_KERNEL);
	if (!pcm)
		return -ENOMEM;
	memcpy(pcm, mt6572_suspend_pcm, sizeof(mt6572_suspend_pcm));

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;
	eint = platform_get_irq(pdev, 1);
	if (eint < 0)
		return eint;
	timer = of_parse_phandle(dev->of_node, "mediatek,wakeup-timer", 0);
	if (!timer)
		return -EINVAL;
	ret = of_address_to_resource(timer, 0, &gpt_res);
	gpt_irq = of_irq_get(timer, 0);
	of_node_put(timer);
	if (ret)
		return ret;
	if (gpt_irq < 0)
		return gpt_irq;
	if (resource_size(&gpt_res) < GPT3_COMPARE + sizeof(u32))
		return -EINVAL;
	/* Share the GPT resource with the clockevent driver, using GPT3 only. */
	spm->gpt = devm_ioremap(dev, gpt_res.start, resource_size(&gpt_res));
	if (!spm->gpt)
		return -ENOMEM;

	ret = mt6572_spm_init_gic(spm, irq, eint, gpt_irq);
	if (ret)
		return dev_err_probe(dev, ret, "SPM wake IRQ has no GIC mapping\n");
	ret = devm_request_irq(dev, irq, mt6572_spm_irq, IRQF_NO_SUSPEND,
			       dev_name(dev), spm);
	if (ret)
		return ret;

	mt6572_spm_init_trace(spm);
	if (cpu0_mode == U32_MAX) {
		cpu0_mode = MT6572_CPU0_RETENTION;
		if (of_property_read_bool(dev->of_node, "mediatek,cpu0-power-down") &&
		    spm->sramrom && spm->mcusys && spm->wdt && spm->gic_cpu)
			cpu0_mode = MT6572_CPU0_POWER_DOWN;
	}
	system_spm = spm;
	suspend_set_ops(&mt6572_spm_ops);
	dev_info(dev, "system suspend with pcm_suspend_v26-42\n");
	return 0;
}

static const struct of_device_id mt6572_spm_of_match[] = {
	{ .compatible = "mediatek,mt6572-spm-suspend" },
	{ }
};

static struct platform_driver mt6572_spm_driver = {
	.probe = mt6572_spm_probe,
	.driver = {
		.name = "mt6572-spm-suspend",
		.of_match_table = mt6572_spm_of_match,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(mt6572_spm_driver);
