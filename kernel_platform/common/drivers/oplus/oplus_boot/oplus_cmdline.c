// SPDX-License-Identifier: GPL-2.0-only
/*
 * Safe Oplus boot cmdline compatibility layer for Xiaomi abl (sapphire).
 * Provides default values and safe bootargs lookup when OPPO-specific
 * bootloader parameters are absent.
 */
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/string.h>
#include <soc/oplus/boot/boot_mode.h>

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

static bool search_kv_in_str(const char *src, const char *key,
			     char *out, size_t out_sz)
{
	const char *p;
	size_t key_len, i;

	if (!src || !key || !out || out_sz < 2)
		return false;

	key_len = strlen(key);
	p = src;
	while ((p = strstr(p, key)) != NULL) {
		if ((p == src || p[-1] == ' ' || p[-1] == '\t' || p[-1] == '\n') &&
		    p[key_len] == '=') {
			p += key_len + 1;
			for (i = 0; i < out_sz - 1 && p[i] &&
			     p[i] != ' ' && p[i] != '\t' && p[i] != '\n'; i++)
				out[i] = p[i];
			out[i] = '\0';
			return i > 0;
		}
		p += key_len;
	}
	return false;
}

bool oplus_bootarg_get_value(const char *key, char *out, size_t out_sz)
{
	struct device_node *of_chosen;
	const char *bootargs = NULL;
	bool found = false;

	if (!key || !out || out_sz < 2)
		return false;

	out[0] = '\0';

	if (saved_command_line &&
	    search_kv_in_str(saved_command_line, key, out, out_sz))
		return true;

	of_chosen = of_find_node_by_path("/chosen");
	if (!of_chosen)
		of_chosen = of_find_node_by_path("/chosen@0");
	if (!of_chosen)
		return false;

	if (!of_property_read_string(of_chosen, "bootargs", &bootargs) && bootargs)
		found = search_kv_in_str(bootargs, key, out, out_sz);

	of_node_put(of_chosen);
	return found;
}
EXPORT_SYMBOL(oplus_bootarg_get_value);

bool oplus_is_recovery_mode(void)
{
	static int cached = -1;
	char val[64];

	if (cached != -1)
		return cached != 0;

	if (strstr(bootmode, "recovery") || strstr(oplus_ftm_mode, "recovery")) {
		cached = 1;
		return true;
	}

	if (oplus_bootarg_get_value("androidboot.mode", val, sizeof(val)) &&
	    strstr(val, "recovery")) {
		cached = 1;
		return true;
	}

	if (oplus_bootarg_get_value("oplusboot.mode", val, sizeof(val)) &&
	    strstr(val, "recovery")) {
		cached = 1;
		return true;
	}

	if (saved_command_line &&
	    (strstr(saved_command_line, "androidboot.mode=recovery") ||
	     strstr(saved_command_line, "oplusboot.mode=recovery"))) {
		cached = 1;
		return true;
	}

	cached = 0;
	return false;
}
EXPORT_SYMBOL(oplus_is_recovery_mode);

bool oplus_is_charger_mode(void)
{
	static int cached = -1;
	char val[64];

	if (cached != -1)
		return cached != 0;

	if (strstr(bootmode, "charger") || !strcmp(charger_present, "1")) {
		cached = 1;
		return true;
	}

	if (oplus_bootarg_get_value("androidboot.mode", val, sizeof(val)) &&
	    strstr(val, "charger")) {
		cached = 1;
		return true;
	}

	if (saved_command_line && strstr(saved_command_line, "androidboot.mode=charger")) {
		cached = 1;
		return true;
	}

	cached = 0;
	return false;
}
EXPORT_SYMBOL(oplus_is_charger_mode);

bool check_ftmaging_from_bootargs(void);
bool check_ftmaging_from_bootargs(void)
{
	char val[64];

	if (oplus_bootarg_get_value("oplus_ftm_mode", val, sizeof(val)))
		return strstr(val, "ftmaging") != NULL;

	return false;
}
EXPORT_SYMBOL(check_ftmaging_from_bootargs);

MODULE_DESCRIPTION("Oplus boot cmdline compatibility for Xiaomi abl");
MODULE_LICENSE("GPL v2");
