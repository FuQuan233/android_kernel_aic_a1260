// SPDX-License-Identifier: GPL-2.0-only
/*
 * MT6572 system sleep using the MediaTek BSP PCM. Keep the LK display
 * pipeline and memory fabric powered while Linux is suspended.
 */
#include <linux/clk.h>
#include <linux/moduleparam.h>
#include <linux/of_irq.h>
#include <linux/cpu.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/irqchip/arm-gic.h>
#include <linux/of_address.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/suspend.h>

#include <asm/proc-fns.h>
#include <asm/smp_plat.h>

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

static unsigned int gpt_timeout_ms;
module_param(gpt_timeout_ms, uint, 0644);
MODULE_PARM_DESC(gpt_timeout_ms, "Optional wake guard in milliseconds (0 or 100-120000)");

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
	void __iomem *gpt;
	unsigned int nr_gic_banks;
	unsigned int spm_hwirq;
	unsigned int eint_hwirq;
	unsigned int gpt_hwirq;
	struct device *dev;
	dma_addr_t pcm_dma;
};

static struct mt6572_spm *system_spm;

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

static int mt6572_pcm_prepare(struct mt6572_spm *spm, bool gpt_guard)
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

	/* Retain CPU0 and infrastructure power while exercising clock sleep. */
	val = readl(base + SPM_CLK_CON);
	val |= CLK_DISABLE_DORM_PWR | CLK_DISABLE_INFRA_PWR |
		CLK_LOCK_INFRA_DCM | CLK_SRCLKENA_MASK | CLK_CXO32K_REMOVE_MD |
		CLK_SETTLE_FROM_MD;
	writel(val, base + SPM_CLK_CON);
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
	int i, ret, reset_ret;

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
	dev_info(spm->dev, "PCM prepare: power=%#x\n", status);
	ret = mt6572_pcm_prepare(spm, guard_ms != 0);
	if (ret)
		goto restore;
	if (pm_wakeup_pending() || mt6572_spm_eint_pending(spm)) {
		ret = -EBUSY;
		goto restore;
	}

	if (guard_ms) {
		ret = mt6572_gpt_arm(spm->gpt, &gpt_saved, guard_ms);
		if (ret)
			goto restore;
	}

	mt6572_spm_mask_gic(spm, gic_saved, guard_ms != 0);
	writel(PCM_POWER_IO, base + SPM_PCM_PWR_IO_EN);
	writel(PCM_KEY | PCM_IM_SLEEP_DVS | PCM_KICK, base + SPM_PCM_CON0);
	writel(PCM_KEY | PCM_IM_SLEEP_DVS, base + SPM_PCM_CON0);
	cpu_do_idle();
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
	if (guard_ms)
		mt6572_gpt_disarm(spm->gpt, &gpt_saved);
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
	dev_info(spm->dev,
		 "PCM retention: wake=%#x raw=%#x event=%#x ticks=%u GPT IRQ=%#x count=%u pc=%#x fsm=%#x ret=%d reset=%d\n",
		 wake, raw, event, ticks, gpt_irq, gpt_count, pc, fsm, ret, reset_ret);
	return ret ?: reset_ret;
}

static const struct platform_suspend_ops mt6572_spm_ops = {
	.valid = suspend_valid_only_mem,
	.enter = mt6572_spm_enter,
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
	struct resource res;
	int spm_hwirq, eint_hwirq, gpt_hwirq, ret;

	node = of_parse_phandle(spm->dev->of_node, "mediatek,gic", 0);
	if (!node)
		return -EINVAL;

	spm_hwirq = mt6572_spm_gic_hwirq(node, irq);
	eint_hwirq = mt6572_spm_gic_hwirq(node, eint);
	gpt_hwirq = mt6572_spm_gic_hwirq(node, gpt);
	ret = of_address_to_resource(node, 0, &res);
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
