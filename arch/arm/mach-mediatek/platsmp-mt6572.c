// SPDX-License-Identifier: GPL-2.0-only
/*
 * MT6572 CPU1 boot and power control. Register sequence from the MediaTek
 * MT6572 BSP (mt-smp.c and mt_spm_mtcmos.c).
 */

#include <linux/delay.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/sizes.h>
#include <linux/smp.h>

#include <asm/barrier.h>
#include <asm/cacheflush.h>
#include <asm/cp15.h>
#include <asm/proc-fns.h>
#include <asm/smp_plat.h>

#define MT6572_SRAMROM		0x10001400
#define MT6572_SPM		0x10006000

#define BOOT_SLV_CFG		0x00
#define BOOT_SLV_ADDR		0x04
#define SLAVE_JUMP_REG		0x08
#define SLAVE1_MAGIC_REG	0x0c
#define BOOT_SLV_CFG_EN		0x13800001
#define SLAVE1_MAGIC_NUM	0x534c4131

#define SPM_POWERON_CONFIG	0x000
#define SPM_REGWR_EN		((0xb16 << 16) | BIT(0))
#define SPM_FC1_PWR_CON		0x218
#define SPM_FC1_L1_PDN		0x264
#define SPM_PWR_STATUS		0x60c
#define SPM_PWR_STATUS_2ND	0x610
#define SPM_SLEEP_TIMER_STA	0x720

#define PWR_RST_B		BIT(0)
#define PWR_ISO			BIT(1)
#define PWR_ON			BIT(2)
#define PWR_ON_2ND		BIT(3)
#define PWR_CLK_DIS		BIT(4)
#define SRAM_CKISO		BIT(5)
#define SRAM_ISOINT_B		BIT(6)
#define L1_PDN			BIT(0)
#define L1_PDN_ACK		BIT(8)
#define CPU1_PWR_STA		BIT(11)
#define CPU1_STANDBYWFI		BIT(16)

static void __iomem *mt6572_sramrom;
static void __iomem *mt6572_spm;
static bool mt6572_cpu1_booted;

static void mt6572_spm_update(unsigned int reg, u32 clear, u32 set)
{
	writel((readl(mt6572_spm + reg) & ~clear) | set, mt6572_spm + reg);
}

static u32 mt6572_cpu1_status(void)
{
	u32 status = readl(mt6572_spm + SPM_PWR_STATUS) & CPU1_PWR_STA;

	return status | ((readl(mt6572_spm + SPM_PWR_STATUS_2ND) &
			  CPU1_PWR_STA) << 1);
}

static int mt6572_cpu1_start(unsigned int cpu)
{
	u32 status, val;
	int ret;

	if (!mt6572_spm)
		return -ENODEV;

	/* A failed power-off can leave the CPU isolated but still powered.
	 * Assert reset before bringing its SRAM and clocks back.
	 */
	writel(BOOT_SLV_CFG_EN, mt6572_sramrom + BOOT_SLV_CFG);
	writel(__pa_symbol(secondary_startup_arm), mt6572_sramrom + BOOT_SLV_ADDR);
	writel(SPM_REGWR_EN, mt6572_spm + SPM_POWERON_CONFIG);
	mt6572_spm_update(SPM_FC1_PWR_CON, PWR_RST_B, 0);
	mt6572_spm_update(SPM_FC1_PWR_CON, 0, PWR_ON);
	udelay(1);
	mt6572_spm_update(SPM_FC1_PWR_CON, 0, PWR_ON_2ND);
	udelay(3);
	ret = read_poll_timeout_atomic(mt6572_cpu1_status, status,
					status == (CPU1_PWR_STA | (CPU1_PWR_STA << 1)),
					1, 100000, false);
	if (ret)
		goto timeout;

	mt6572_spm_update(SPM_FC1_L1_PDN, L1_PDN, 0);
	udelay(1);
	ret = readl_poll_timeout_atomic(mt6572_spm + SPM_FC1_L1_PDN, val,
					!(val & L1_PDN_ACK), 1, 100000);
	if (ret)
		goto timeout;

	mt6572_spm_update(SPM_FC1_PWR_CON, 0, SRAM_ISOINT_B);
	mt6572_spm_update(SPM_FC1_PWR_CON, PWR_CLK_DIS, 0);
	mt6572_spm_update(SPM_FC1_PWR_CON, PWR_ISO, 0);
	mt6572_spm_update(SPM_FC1_PWR_CON, 0, PWR_CLK_DIS);
	mt6572_spm_update(SPM_FC1_PWR_CON, SRAM_CKISO, 0);
	mt6572_spm_update(SPM_FC1_PWR_CON, 0, PWR_RST_B);
	mt6572_spm_update(SPM_FC1_PWR_CON, PWR_CLK_DIS, 0);
	readl(mt6572_spm + SPM_FC1_PWR_CON);
	dsb(sy);
	arch_send_wakeup_ipi_mask(cpumask_of(cpu));
	return 0;

timeout:
	pr_err("MT6572: CPU1 power-on timed out: status=%#x power=%#x L1=%#x\n",
	       mt6572_cpu1_status(), readl(mt6572_spm + SPM_FC1_PWR_CON),
	       readl(mt6572_spm + SPM_FC1_L1_PDN));
	return ret;
}

static int mt6572_boot_secondary(unsigned int cpu, struct task_struct *idle)
{
	if (!mt6572_sramrom || cpu_logical_map(cpu) != 1)
		return -EINVAL;

	if (mt6572_cpu1_booted)
		return mt6572_cpu1_start(cpu);

	/* The firmware left CPU1 in its mailbox loop for the first boot. */
	writel(__pa_symbol(secondary_startup_arm), mt6572_sramrom + SLAVE_JUMP_REG);
	writel(SLAVE1_MAGIC_NUM, mt6572_sramrom + SLAVE1_MAGIC_REG);
	arch_send_wakeup_ipi_mask(cpumask_of(cpu));
	mt6572_cpu1_booted = true;
	return 0;
}

static void __init mt6572_smp_prepare_cpus(unsigned int max_cpus)
{
	mt6572_sramrom = ioremap(MT6572_SRAMROM, 0x10);
	mt6572_spm = ioremap(MT6572_SPM, SZ_4K);
}

#ifdef CONFIG_HOTPLUG_CPU
static int mt6572_cpu_disable(unsigned int cpu)
{
	if (!mt6572_sramrom || !mt6572_spm || cpu_logical_map(cpu) != 1)
		return -EPERM;
	return 0;
}

static void mt6572_cpu_die(unsigned int cpu)
{
	v7_exit_coherency_flush(louis);
	for (;;)
		cpu_do_idle();
}

static int mt6572_cpu_kill(unsigned int cpu)
{
	u32 val;
	int ret;

	ret = readl_poll_timeout_atomic(mt6572_spm + SPM_SLEEP_TIMER_STA, val,
					val & CPU1_STANDBYWFI, 10, 100000);
	if (ret)
		goto timeout;

	writel(SPM_REGWR_EN, mt6572_spm + SPM_POWERON_CONFIG);
	mt6572_spm_update(SPM_FC1_PWR_CON, 0, PWR_CLK_DIS);
	mt6572_spm_update(SPM_FC1_PWR_CON, 0, SRAM_CKISO);
	mt6572_spm_update(SPM_FC1_PWR_CON, 0, PWR_ISO);
	mt6572_spm_update(SPM_FC1_PWR_CON, SRAM_ISOINT_B, 0);
	mt6572_spm_update(SPM_FC1_PWR_CON, PWR_RST_B, 0);
	mt6572_spm_update(SPM_FC1_L1_PDN, 0, L1_PDN);
	ret = readl_poll_timeout_atomic(mt6572_spm + SPM_FC1_L1_PDN, val,
					val & L1_PDN_ACK, 1, 100000);
	if (ret)
		goto timeout;

	mt6572_spm_update(SPM_FC1_PWR_CON, PWR_ON, 0);
	udelay(1);
	mt6572_spm_update(SPM_FC1_PWR_CON, PWR_ON_2ND, 0);
	udelay(1);
	ret = read_poll_timeout_atomic(mt6572_cpu1_status, val, !val, 1,
					100000, false);
	if (!ret)
		return 1;

timeout:
	pr_err("MT6572: CPU1 power-off timed out: WFI=%#x power=%#x L1=%#x\n",
	       readl(mt6572_spm + SPM_SLEEP_TIMER_STA),
	       readl(mt6572_spm + SPM_FC1_PWR_CON), readl(mt6572_spm + SPM_FC1_L1_PDN));
	return 0;
}
#endif

static const struct smp_operations mt6572_smp_ops __initconst = {
	.smp_prepare_cpus = mt6572_smp_prepare_cpus,
	.smp_boot_secondary = mt6572_boot_secondary,
#ifdef CONFIG_HOTPLUG_CPU
	.cpu_disable = mt6572_cpu_disable,
	.cpu_die = mt6572_cpu_die,
	.cpu_kill = mt6572_cpu_kill,
#endif
};
CPU_METHOD_OF_DECLARE(mt6572_smp, "mediatek,mt6572-smp", &mt6572_smp_ops);
