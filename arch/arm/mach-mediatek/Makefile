# SPDX-License-Identifier: GPL-2.0-only
obj-$(CONFIG_SMP)	+= platsmp.o platsmp-mt6572.o
ifeq ($(CONFIG_MACH_MT6580),y)
obj-$(CONFIG_SMP)	+= platsmp-mt6580.o
obj-$(CONFIG_SUSPEND)	+= pm-mt6580.o sleep-mt6580.o
endif
ifneq ($(filter y,$(CONFIG_MACH_MT6580) $(CONFIG_MTK_MT6572_SPM)),)
obj-$(CONFIG_SUSPEND)	+= sleep-mtk-ca7.o
endif
obj-y			+= mediatek.o
