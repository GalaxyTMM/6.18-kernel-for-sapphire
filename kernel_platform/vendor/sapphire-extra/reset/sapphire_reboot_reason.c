// SPDX-License-Identifier: GPL-2.0-only
/*
 * Record the reboot reason for the Xiaomi ABL on sapphire.
 *
 * The 5.15 tree did this in the downstream msm-poweroff driver. On 6.18 the
 * GKI built-in upstream msm-poweroff owns "qcom,pshold" and only performs the
 * reset, so "reboot bootloader"/"reboot recovery" fell back to a normal boot.
 * This module only writes the reason (IMEM restart_reason + PON spare
 * register) from a high-priority restart handler; the reset itself is left
 * to the existing handlers.
 */
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/reboot.h>
#include <linux/string.h>
#include <linux/input/qpnp-power-on.h>

static void __iomem *restart_reason;

static int sapphire_reboot_reason_notify(struct notifier_block *nb,
					 unsigned long action, void *data)
{
	const char *cmd = data;
	u32 imem = 0x77665501;
	enum pon_restart_reason pon = PON_RESTART_REASON_UNKNOWN;

	if (cmd && !strncmp(cmd, "bootloader", 10)) {
		imem = 0x77665500;
		pon = PON_RESTART_REASON_BOOTLOADER;
	} else if (cmd && !strncmp(cmd, "recovery", 8)) {
		imem = 0x77665502;
		pon = PON_RESTART_REASON_RECOVERY;
	} else if (cmd && !strcmp(cmd, "rtc")) {
		imem = 0x77665503;
		pon = PON_RESTART_REASON_RTC;
	} else if (cmd && !strcmp(cmd, "dm-verity device corrupted")) {
		imem = 0x77665508;
		pon = PON_RESTART_REASON_DMVERITY_CORRUPTED;
	} else if (cmd && !strcmp(cmd, "dm-verity enforcing")) {
		imem = 0x77665509;
		pon = PON_RESTART_REASON_DMVERITY_ENFORCE;
	} else if (cmd && !strcmp(cmd, "keys clear")) {
		imem = 0x7766550a;
		pon = PON_RESTART_REASON_KEYS_CLEAR;
	} else if (cmd && (!strncmp(cmd, "edl", 3) || !strncmp(cmd, "download", 8))) {
		pr_emerg("sapphire_reboot_reason: blocking '%s' request -> normal reboot (anti-EDL)\n",
			 cmd);
		imem = 0x77665501;
		pon = PON_RESTART_REASON_UNKNOWN;
	}

	if (pon != PON_RESTART_REASON_UNKNOWN) {
		qpnp_pon_set_restart_reason(pon);
		/*
		 * IMEM only survives a warm reset; like the 5.15 msm-poweroff,
		 * ask for one so the ABL sees the reason (PSCI SYSTEM_RESET2).
		 */
		reboot_mode = REBOOT_WARM;
	}
	pr_emerg("sapphire_reboot_reason: cmd=%s imem=0x%08x pon=%d\n",
		 cmd ? cmd : "(null)", imem, pon);
	if (restart_reason)
		__raw_writel(imem, restart_reason);

	return NOTIFY_DONE;
}

static struct notifier_block sapphire_reboot_reason_nb = {
	.notifier_call = sapphire_reboot_reason_notify,
	.priority = 255,
};

static int __init sapphire_reboot_reason_init(void)
{
	struct device_node *np;

	np = of_find_compatible_node(NULL, NULL, "qcom,msm-imem-restart_reason");
	if (np) {
		restart_reason = of_iomap(np, 0);
		of_node_put(np);
	}
	if (!restart_reason)
		pr_warn("sapphire_reboot_reason: no IMEM restart_reason, PON only\n");
	else
		pr_info("sapphire_reboot_reason: hard_reset_stored=%d previous IMEM restart_reason=0x%08x\n", qpnp_pon_check_hard_reset_stored(),
			__raw_readl(restart_reason));

	return register_restart_handler(&sapphire_reboot_reason_nb);
}

static void __exit sapphire_reboot_reason_exit(void)
{
	unregister_restart_handler(&sapphire_reboot_reason_nb);
	if (restart_reason)
		iounmap(restart_reason);
}

module_init(sapphire_reboot_reason_init);
module_exit(sapphire_reboot_reason_exit);
MODULE_DESCRIPTION("sapphire reboot reason for the Xiaomi ABL");
MODULE_LICENSE("GPL");
