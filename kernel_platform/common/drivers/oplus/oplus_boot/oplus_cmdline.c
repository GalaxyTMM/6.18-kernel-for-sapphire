// SPDX-License-Identifier: GPL-2.0-only
/*
 * Safe Oplus boot cmdline compatibility layer for Xiaomi abl (sapphire).
 * Provides default values when OPPO-specific bootloader parameters are absent.
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/string.h>

#define MAX_OPLUS_CMDLINE_LEN 1024

char build_variant[MAX_OPLUS_CMDLINE_LEN] = "user";
EXPORT_SYMBOL(build_variant);
module_param_string(buildvariant, build_variant, MAX_OPLUS_CMDLINE_LEN, 0600);
MODULE_PARM_DESC(buildvariant, "buildvariant=<buildvariant>");

char cdt[MAX_OPLUS_CMDLINE_LEN] = "1";
EXPORT_SYMBOL(cdt);
module_param_string(cdt_intergrity, cdt, MAX_OPLUS_CMDLINE_LEN, 0600);
MODULE_PARM_DESC(cdt_intergrity, "cdt_intergrity=<cdt_intergrity>");

char serial_no[MAX_OPLUS_CMDLINE_LEN] = "0";
EXPORT_SYMBOL(serial_no);
module_param_string(serialno, serial_no, MAX_OPLUS_CMDLINE_LEN, 0600);
MODULE_PARM_DESC(serialno, "serialno=<serialno>");

char sim_card_num[MAX_OPLUS_CMDLINE_LEN] = "1";
EXPORT_SYMBOL(sim_card_num);
module_param_string(simcardnum, sim_card_num, MAX_OPLUS_CMDLINE_LEN, 0600);

char oplus_ftm_mode[MAX_OPLUS_CMDLINE_LEN] = "normal";
EXPORT_SYMBOL(oplus_ftm_mode);
module_param_string(oplus_ftm_mode, oplus_ftm_mode, MAX_OPLUS_CMDLINE_LEN, 0600);

char startup_mode[MAX_OPLUS_CMDLINE_LEN] = "normal";
EXPORT_SYMBOL(startup_mode);
module_param_string(startup_mode, startup_mode, MAX_OPLUS_CMDLINE_LEN, 0600);

char charger_present[MAX_OPLUS_CMDLINE_LEN] = "0";
EXPORT_SYMBOL(charger_present);
module_param_string(charger_present, charger_present, MAX_OPLUS_CMDLINE_LEN, 0600);

char bootmode[MAX_OPLUS_CMDLINE_LEN] = "normal";
EXPORT_SYMBOL(bootmode);
module_param_string(bootmode, bootmode, MAX_OPLUS_CMDLINE_LEN, 0600);

bool check_ftmaging_from_bootargs(void);
bool check_ftmaging_from_bootargs(void)
{
	struct device_node *of_chosen;
	const char *bootargs = NULL;

	of_chosen = of_find_node_by_path("/chosen");
	if (!of_chosen)
		of_chosen = of_find_node_by_path("/chosen@0");
	if (!of_chosen)
		return false;

	if (of_property_read_string(of_chosen, "bootargs", &bootargs)) {
		of_node_put(of_chosen);
		return false;
	}

	of_node_put(of_chosen);
	return bootargs && strstr(bootargs, "oplus_ftm_mode=ftmaging");
}
EXPORT_SYMBOL(check_ftmaging_from_bootargs);

MODULE_DESCRIPTION("Oplus boot cmdline compatibility for Xiaomi abl");
MODULE_LICENSE("GPL v2");
