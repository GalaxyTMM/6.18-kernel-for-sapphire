subdir-ccflags-y += -I$(srctree)/drivers/oplus/include \
	-Wno-missing-prototypes -Wno-missing-declarations \
	-Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable \
	-Wno-strict-prototypes -Wno-sizeof-pointer-memaccess

obj-$(CONFIG_OPLUS_BOOT)		+= oplus_boot/
obj-$(CONFIG_OPLUS_FORCE_SHUTDOWN)	+= force_shutdown/
obj-$(CONFIG_OPLUS_PROJECT)		+= oplus_project/
obj-$(CONFIG_OPLUS_DEVICE_INFO)		+= device_info/
obj-$(CONFIG_OPLUS_VNET)		+= oplus_vnet/
obj-$(CONFIG_OPLUS_HANS)		+= hans/
obj-$(CONFIG_OPLUS_MEM_CORE)		+= mm/oplus_mem_root.o
obj-$(CONFIG_OPLUS_PROCESS_RECLAIM)	+= mm/process_reclaim/
obj-$(CONFIG_OPLUS_PROACTIVE_COMPACT)	+= mm/proactive_compact/
obj-$(CONFIG_OPLUS_DUMP_TASKS_MEM)	+= mm/dump_tasks_mem/
obj-$(CONFIG_OPLUS_SIGKILL_DIAGNOSIS)	+= mm/sigkill_diagnosis/
obj-$(CONFIG_OPLUS_KSWAPD_OPT)		+= mm/kswapd_opt/
obj-$(CONFIG_OPLUS_FMONITOR)		+= fmonitor/
