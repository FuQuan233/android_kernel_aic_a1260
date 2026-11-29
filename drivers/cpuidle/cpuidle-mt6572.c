// SPDX-License-Identifier: GPL-2.0-only

#include <linux/cpuidle.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/of.h>

#include <asm/cpuidle.h>

static struct cpuidle_driver mt6572_idle_driver = {
	.name = "mt6572_idle",
	.owner = THIS_MODULE,
	.states[0] = ARM_CPUIDLE_WFI_STATE,
	.state_count = 1,
};

static int __init mt6572_cpuidle_init(void)
{
	if (!of_machine_is_compatible("mediatek,mt6572"))
		return -ENODEV;

	return cpuidle_register(&mt6572_idle_driver, NULL);
}
device_initcall(mt6572_cpuidle_init);
