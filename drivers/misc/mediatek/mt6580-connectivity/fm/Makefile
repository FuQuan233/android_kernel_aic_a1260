# SPDX-License-Identifier: GPL-2.0-only
# Original MT6627 driver from drsami/mt6572_kernel c4b775c43294.
ccflags-y += -I$(src)/inc -I$(src)/mt6627/inc -I$(src)/../include -I$(src)/../linux/include -I$(src)/../core/include
ccflags-y += -DMT6627_FM -DCFG_WMT_LTE_COEX_HANDLING=0
CFLAGS_core/fm_link.o += -Wno-array-bounds
CFLAGS_core/fm_eint.o += -Wno-array-bounds
CFLAGS_mt6627/pub/mt6627_fm_lib.o += -Wno-array-bounds

obj-y += mt6627-radio.o
mt6627-radio-y := core/fm_module.o core/fm_main.o core/fm_config.o
mt6627-radio-y += core/fm_rds_parser.o core/fm_patch.o core/fm_utils.o
mt6627-radio-y += core/fm_link.o core/fm_eint.o
mt6627-radio-y += mt6627/pub/mt6627_fm_lib.o mt6627/pub/mt6627_fm_rds.o
mt6627-radio-y += mt6627/pub/mt6627_fm_cmd.o mt6627/pub/mt6627_fm_config.o
