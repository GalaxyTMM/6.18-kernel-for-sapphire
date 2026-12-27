# SPDX-License-Identifier: GPL-2.0-only
# Stage 2 Oplus BSP external modules for SM6225 (sapphire) / Linux 6.18
# Note: oplus_bsp_frame_boost is now built-in (=y) in drivers/oplus/frame_boost/

ccflags-y += -I$(src) -Wno-missing-prototypes -Wno-missing-declarations \
	-Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable

obj-m += oplus_bsp_sched_assist.o
obj-m += oplus_bsp_zram_opt.o
obj-m += oplus_bsp_dynamic_readahead.o
obj-m += oplus_bsp_uxmem_opt.o
obj-m += oplus_bsp_hybridswap_zram.o
obj-m += horae_shell_temp.o
