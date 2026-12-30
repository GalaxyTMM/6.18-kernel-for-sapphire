// SPDX-License-Identifier: GPL-2.0-only
/*
 * Hardware-safe Oplus 33W SuperVOOC bridge for Xiaomi Redmi Note 13 4G (sapphire).
 *
 * Bridges native sapphire power_supply nodes (battery, usb, sc-cp-standalone,
 * batt_verify) to /sys/class/oplus_chg/{battery,usb}/ expected by ColorOS 17
 * SystemUI, Settings, and horae. Does NOT replace or bypass native smb5,
 * qcom_qpnp_qg, sc8541 charge pump, PD PPS, OVP, OCP, or OTP hardware controls.
 *
 * Zero parasitic wakelocks: polls every 5s strictly while USB is online and
 * stops completely when unplugged so s2idle deep sleep is unaffected.
 */
#define pr_fmt(fmt) "oplus_chg: " fmt

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/device.h>
#include <linux/power_supply.h>
#include <linux/workqueue.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/atomic.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <soc/oplus/boot/boot_mode.h>

#define OPLUS_CHG_POLL_MS		5000
#define OPLUS_CHG_HW_MAX_UA		6000000 /* sapphire 33W CP battery-side max */
#define OPLUS_CHG_MIN_SAFE_UA		500000
#define OPLUS_CHG_COOL_DOWN_MAX		16
#define OPLUS_CHG_VOOC_PROJECT_33W	1

/* chg_type mapping matching ColorOS expectations */
enum {
	OPLUS_CHG_TYPE_UNKNOWN = 0,
	OPLUS_CHG_TYPE_DCP = 1,
	OPLUS_CHG_TYPE_CDP = 2,
	OPLUS_CHG_TYPE_SDP = 3,
	OPLUS_CHG_TYPE_SVOOC = 4,
};

struct oplus_chg_state {
	struct class *cls;
	struct device *bat_dev;
	struct device *usb_dev;
	struct delayed_work poll_work;
	struct notifier_block psy_nb;
	struct mutex lock;

	int usb_online;
	int otg_online;
	int sc_online;
	int usb_type_raw;
	int chg_type;
	int fastchg_mode;
	int voocchg_ing;
	int supervooc_status;
	int pd_svooc;
	int adapter_wattage;
	int chg_wattage;
	int usb_voltage_mv;
	int usb_current_ma;

	int bat_status;
	int bat_present;
	int bat_capacity;
	int bat_voltage_mv;
	int bat_current_ma;
	int bat_temp;		/* tenths of degC */
	int bat_cc;
	int bat_fcc_mah;
	int bat_design_cap_mah;
	int bat_rm_mah;
	int bat_soh;
	int bat_ttf_sec;
	int bat_auth;
	int hw_max_ua;

	int cool_down;
	int mmi_chg_enable;
	int notify_code;
	int bcc_current_ma;
	int last_applied_ua;
	bool poll_active;
	bool readonly_mode;
	bool bat_valid;
	int init_retries;
};

static struct oplus_chg_state g_chg;

static int psy_read_int(struct power_supply *psy, enum power_supply_property psp,
			int *out)
{
	union power_supply_propval val = {0};
	int ret;

	if (!psy || !out)
		return -ENODEV;
	ret = power_supply_get_property(psy, psp, &val);
	if (ret < 0)
		return ret;
	*out = val.intval;
	return 0;
}

static int oplus_chg_temp_limit_ua(int temp_dc)
{
	/* Hardware-safe smooth 33W thermal curve (tenths of degC) */
	if (temp_dc < 0 || temp_dc >= 450)
		return 1000000;	/* safe floor; SMB5/OTP cuts off if critical */
	if (temp_dc >= 430)
		return 2000000;	/* ~11 W */
	if (temp_dc >= 420)
		return 3200000;	/* ~18 W */
	if (temp_dc >= 400)
		return 4000000;	/* ~22 W */
	if (temp_dc >= 380)
		return 4900000;	/* ~27 W */
	return OPLUS_CHG_HW_MAX_UA; /* <38 C: full 33 W class */
}

static int oplus_chg_cooldown_limit_ua(int level)
{
	static const int cd_table[OPLUS_CHG_COOL_DOWN_MAX + 1] = {
		6000000, /* 0: no extra cap */
		5500000, 5000000, 4600000, 4200000,
		3800000, 3400000, 3000000, 2700000,
		2400000, 2100000, 1800000, 1500000,
		1200000, 1000000, 800000, 500000,
	};

	level = clamp(level, 0, OPLUS_CHG_COOL_DOWN_MAX);
	return cd_table[level];
}

static void oplus_chg_apply_throttle(struct power_supply *bat_psy)
{
	int target_ua, temp_cap, cd_cap, hw_cap;
	union power_supply_propval val;

	if (g_chg.readonly_mode || !bat_psy || !g_chg.usb_online)
		return;

	if (!g_chg.mmi_chg_enable) {
		target_ua = 0;
	} else {
		hw_cap = (g_chg.hw_max_ua > 0) ?
			 min(g_chg.hw_max_ua, OPLUS_CHG_HW_MAX_UA) :
			 OPLUS_CHG_HW_MAX_UA;
		temp_cap = oplus_chg_temp_limit_ua(g_chg.bat_temp);
		cd_cap = oplus_chg_cooldown_limit_ua(g_chg.cool_down);
		target_ua = min3(hw_cap, temp_cap, cd_cap);
		target_ua = max(target_ua, OPLUS_CHG_MIN_SAFE_UA);
	}

	if (target_ua == g_chg.last_applied_ua)
		return;

	val.intval = target_ua;
	if (power_supply_set_property(bat_psy,
				      POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX,
				      &val) == 0)
		g_chg.last_applied_ua = target_ua;
}

static void oplus_chg_refresh_locked(void)
{
	struct power_supply *bat_psy, *usb_psy, *cp_psy, *auth_psy;
	int tmp = 0, usb_v_uv = 0, usb_i_ua = 0, bat_v_uv = 0, bat_i_ua = 0;
	int cp_online = 0, auth_ok = 1;
	u64 usb_mw = 0, bat_mw = 0, real_mw = 0;
	bool pd_like, is_fast;

	bat_psy = power_supply_get_by_name("battery");
	usb_psy = power_supply_get_by_name("usb");
	cp_psy = power_supply_get_by_name("sc-cp-standalone");
	auth_psy = power_supply_get_by_name("batt_verify");

	if (usb_psy) {
		if (!psy_read_int(usb_psy, POWER_SUPPLY_PROP_ONLINE, &tmp))
			g_chg.usb_online = !!tmp;
		if (!psy_read_int(usb_psy, POWER_SUPPLY_PROP_TYPE, &tmp))
			g_chg.usb_type_raw = tmp;
		if (!psy_read_int(usb_psy, POWER_SUPPLY_PROP_VOLTAGE_NOW, &tmp))
			usb_v_uv = max(tmp, 0);
		if (!psy_read_int(usb_psy, POWER_SUPPLY_PROP_CURRENT_NOW, &tmp))
			usb_i_ua = abs(tmp);
		g_chg.usb_voltage_mv = usb_v_uv / 1000;
		g_chg.usb_current_ma = usb_i_ua / 1000;
		power_supply_put(usb_psy);
	}

	if (cp_psy) {
		if (!psy_read_int(cp_psy, POWER_SUPPLY_PROP_ONLINE, &tmp))
			cp_online = !!tmp;
		g_chg.sc_online = cp_online;
		power_supply_put(cp_psy);
	} else {
		g_chg.sc_online = 0;
	}

	if (auth_psy) {
		if (!psy_read_int(auth_psy, POWER_SUPPLY_PROP_AUTHENTIC, &tmp))
			auth_ok = !!tmp;
		power_supply_put(auth_psy);
	}
	g_chg.bat_auth = auth_ok;

	if (bat_psy) {
		bool got_cap = false;
		int cap_tmp = 0;

		if (!psy_read_int(bat_psy, POWER_SUPPLY_PROP_STATUS, &tmp))
			g_chg.bat_status = tmp;
		if (!psy_read_int(bat_psy, POWER_SUPPLY_PROP_PRESENT, &tmp))
			g_chg.bat_present = !!tmp;
		if (!psy_read_int(bat_psy, POWER_SUPPLY_PROP_VOLTAGE_NOW, &tmp))
			bat_v_uv = max(tmp, 0);
		if (!psy_read_int(bat_psy, POWER_SUPPLY_PROP_CAPACITY, &cap_tmp)) {
			cap_tmp = clamp(cap_tmp, 0, 100);
			/* Guard against bogus 0% glitch while battery voltage is healthy */
			if (cap_tmp > 0 || (bat_v_uv > 0 && bat_v_uv < 3450000)) {
				g_chg.bat_capacity = cap_tmp;
				got_cap = true;
			}
		}
		if (!psy_read_int(bat_psy, POWER_SUPPLY_PROP_CURRENT_NOW, &tmp))
			bat_i_ua = tmp;
		if (!psy_read_int(bat_psy, POWER_SUPPLY_PROP_TEMP, &tmp))
			g_chg.bat_temp = tmp;
		if (!psy_read_int(bat_psy, POWER_SUPPLY_PROP_CYCLE_COUNT, &tmp))
			g_chg.bat_cc = max(tmp, 0);
		if (!psy_read_int(bat_psy, POWER_SUPPLY_PROP_CHARGE_FULL, &tmp))
			g_chg.bat_fcc_mah = max(tmp / 1000, 0);
		if (!psy_read_int(bat_psy, POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN, &tmp))
			g_chg.bat_design_cap_mah = max(tmp / 1000, 0);
		if (!psy_read_int(bat_psy, POWER_SUPPLY_PROP_CHARGE_COUNTER, &tmp))
			g_chg.bat_rm_mah = max(tmp / 1000, 0);
		if (g_chg.bat_design_cap_mah > 0 && g_chg.bat_fcc_mah > 0)
			g_chg.bat_soh = clamp(g_chg.bat_fcc_mah * 100 /
					      g_chg.bat_design_cap_mah, 1, 100);
		else
			g_chg.bat_soh = 100;
		if (!psy_read_int(bat_psy, POWER_SUPPLY_PROP_TIME_TO_FULL_NOW, &tmp))
			g_chg.bat_ttf_sec = max(tmp, 0);
		if (!g_chg.hw_max_ua &&
		    !psy_read_int(bat_psy, POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX, &tmp) &&
		    tmp > 0)
			g_chg.hw_max_ua = min(tmp, OPLUS_CHG_HW_MAX_UA);

		if (bat_v_uv > 0)
			g_chg.bat_voltage_mv = bat_v_uv / 1000;
		g_chg.bat_current_ma = bat_i_ua / 1000;
		if (got_cap && bat_v_uv > 0)
			g_chg.bat_valid = true;
	}

	if (!g_chg.usb_online) {
		g_chg.chg_type = OPLUS_CHG_TYPE_UNKNOWN;
		g_chg.fastchg_mode = 0;
		g_chg.voocchg_ing = 0;
		g_chg.supervooc_status = 0;
		g_chg.pd_svooc = 0;
		g_chg.adapter_wattage = 0;
		g_chg.chg_wattage = 0;
		g_chg.bcc_current_ma = 0;
		g_chg.last_applied_ua = -1;
	} else {
		usb_mw = div_u64((u64)g_chg.usb_voltage_mv * (u64)g_chg.usb_current_ma, 1000ULL);
		if (g_chg.bat_status == POWER_SUPPLY_STATUS_CHARGING)
			bat_mw = div_u64((u64)g_chg.bat_voltage_mv *
					 (u64)abs(g_chg.bat_current_ma), 1000ULL);
		real_mw = max(usb_mw, bat_mw);
		g_chg.chg_wattage = (int)div_u64(real_mw + 500ULL, 1000ULL);

		pd_like = (g_chg.usb_type_raw == POWER_SUPPLY_TYPE_USB_PD ||
			   g_chg.usb_type_raw == POWER_SUPPLY_TYPE_USB_PD_DRP);
		is_fast = (g_chg.sc_online != 0) ||
			  (pd_like && (g_chg.usb_voltage_mv >= 7500 || real_mw >= 15000ULL));

		if (is_fast) {
			g_chg.chg_type = OPLUS_CHG_TYPE_SVOOC;
			g_chg.fastchg_mode = 1;
			g_chg.voocchg_ing = 1;
			g_chg.supervooc_status = 1;
			g_chg.pd_svooc = 1;
			g_chg.adapter_wattage = 33;
			g_chg.bcc_current_ma = min(abs(g_chg.bat_current_ma), 6000);
		} else {
			g_chg.fastchg_mode = 0;
			g_chg.voocchg_ing = 0;
			g_chg.supervooc_status = 0;
			g_chg.pd_svooc = 0;
			g_chg.adapter_wattage = g_chg.chg_wattage;
			g_chg.bcc_current_ma = abs(g_chg.bat_current_ma);
			switch (g_chg.usb_type_raw) {
			case POWER_SUPPLY_TYPE_USB_CDP:
				g_chg.chg_type = OPLUS_CHG_TYPE_CDP;
				break;
			case POWER_SUPPLY_TYPE_USB:
				g_chg.chg_type = OPLUS_CHG_TYPE_SDP;
				break;
			case POWER_SUPPLY_TYPE_USB_DCP:
			case POWER_SUPPLY_TYPE_USB_PD:
			case POWER_SUPPLY_TYPE_USB_PD_DRP:
				g_chg.chg_type = OPLUS_CHG_TYPE_DCP;
				break;
			default:
				g_chg.chg_type = OPLUS_CHG_TYPE_DCP;
				break;
			}
		}

		oplus_chg_apply_throttle(bat_psy);
	}

	if (bat_psy)
		power_supply_put(bat_psy);
}

static void oplus_chg_poll_fn(struct work_struct *work)
{
	bool keep_polling = false;
	unsigned int next_ms = OPLUS_CHG_POLL_MS;

	mutex_lock(&g_chg.lock);
	oplus_chg_refresh_locked();
	if (g_chg.usb_online) {
		keep_polling = true;
		next_ms = OPLUS_CHG_POLL_MS;
	} else if (!g_chg.bat_valid && g_chg.init_retries > 0) {
		g_chg.init_retries--;
		keep_polling = true;
		next_ms = 2000;
	}
	g_chg.poll_active = keep_polling;
	mutex_unlock(&g_chg.lock);

	if (keep_polling)
		schedule_delayed_work(&g_chg.poll_work, msecs_to_jiffies(next_ms));
}

static int oplus_chg_psy_cb(struct notifier_block *nb, unsigned long event, void *ptr)
{
	struct power_supply *psy = ptr;

	if (event != PSY_EVENT_PROP_CHANGED || !psy || !psy->desc || !psy->desc->name)
		return NOTIFY_OK;

	if (!strcmp(psy->desc->name, "usb") ||
	    !strcmp(psy->desc->name, "sc-cp-standalone") ||
	    !strcmp(psy->desc->name, "battery")) {
		mod_delayed_work(system_wq, &g_chg.poll_work, msecs_to_jiffies(50));
	}
	return NOTIFY_OK;
}

/* ---- sysfs helpers ---- */
#define CHG_BAT_RO_ATTR(_name, _field) \
static ssize_t bat_##_name##_show(struct device *d, struct device_attribute *a, char *buf) \
{ \
	int v; \
	mutex_lock(&g_chg.lock); \
	if (!g_chg.bat_valid) \
		oplus_chg_refresh_locked(); \
	v = g_chg._field; \
	mutex_unlock(&g_chg.lock); \
	return sysfs_emit(buf, "%d\n", v); \
} \
static struct device_attribute dev_attr_bat_##_name = \
	__ATTR(_name, 0444, bat_##_name##_show, NULL)

CHG_BAT_RO_ATTR(chg_type, chg_type);
CHG_BAT_RO_ATTR(fastchg_mode, fastchg_mode);
CHG_BAT_RO_ATTR(voocchg_ing, voocchg_ing);
CHG_BAT_RO_ATTR(supervooc_status, supervooc_status);
CHG_BAT_RO_ATTR(notify_code, notify_code);
CHG_BAT_RO_ATTR(current_now, bat_current_ma);
CHG_BAT_RO_ATTR(voltage_now, bat_voltage_mv);
CHG_BAT_RO_ATTR(temp, bat_temp);
CHG_BAT_RO_ATTR(capacity, bat_capacity);
CHG_BAT_RO_ATTR(ui_soc, bat_capacity);
CHG_BAT_RO_ATTR(authenticate, bat_auth);
CHG_BAT_RO_ATTR(battery_cc, bat_cc);
CHG_BAT_RO_ATTR(battery_fcc, bat_fcc_mah);
CHG_BAT_RO_ATTR(design_capacity, bat_design_cap_mah);
CHG_BAT_RO_ATTR(battery_rm, bat_rm_mah);
CHG_BAT_RO_ATTR(battery_soh, bat_soh);
CHG_BAT_RO_ATTR(bcc_current, bcc_current_ma);
CHG_BAT_RO_ATTR(chg_wattage, chg_wattage);
CHG_BAT_RO_ATTR(adapter_wattage, adapter_wattage);
CHG_BAT_RO_ATTR(time_to_full_now, bat_ttf_sec);

static ssize_t bat_vooc_project_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "%d\n", OPLUS_CHG_VOOC_PROJECT_33W);
}
static struct device_attribute dev_attr_bat_vooc_project =
	__ATTR(vooc_project, 0444, bat_vooc_project_show, NULL);

static ssize_t bat_short_c_idle_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "0\n");
}
static struct device_attribute dev_attr_bat_short_c_in_idle =
	__ATTR(short_c_batt_in_idle, 0444, bat_short_c_idle_show, NULL);
static struct device_attribute dev_attr_bat_short_c_update =
	__ATTR(short_c_batt_update_change, 0444, bat_short_c_idle_show, NULL);

static ssize_t bat_cool_down_show(struct device *d, struct device_attribute *a, char *buf)
{
	int v;

	mutex_lock(&g_chg.lock);
	v = g_chg.cool_down;
	mutex_unlock(&g_chg.lock);
	return sysfs_emit(buf, "%d\n", v);
}

static ssize_t bat_cool_down_store(struct device *d, struct device_attribute *a,
				   const char *buf, size_t count)
{
	int val;

	if (kstrtoint(buf, 0, &val))
		return -EINVAL;
	val = clamp(val, 0, OPLUS_CHG_COOL_DOWN_MAX);

	mutex_lock(&g_chg.lock);
	g_chg.cool_down = val;
	oplus_chg_refresh_locked();
	mutex_unlock(&g_chg.lock);
	return count;
}
static struct device_attribute dev_attr_bat_cool_down =
	__ATTR(cool_down, 0664, bat_cool_down_show, bat_cool_down_store);

static ssize_t bat_mmi_chg_show(struct device *d, struct device_attribute *a, char *buf)
{
	int v;

	mutex_lock(&g_chg.lock);
	v = g_chg.mmi_chg_enable;
	mutex_unlock(&g_chg.lock);
	return sysfs_emit(buf, "%d\n", v);
}

static ssize_t bat_mmi_chg_store(struct device *d, struct device_attribute *a,
				 const char *buf, size_t count)
{
	int val;

	if (kstrtoint(buf, 0, &val))
		return -EINVAL;

	mutex_lock(&g_chg.lock);
	g_chg.mmi_chg_enable = val ? 1 : 0;
	oplus_chg_refresh_locked();
	mutex_unlock(&g_chg.lock);
	return count;
}
static struct device_attribute dev_attr_bat_mmi_charging_enable =
	__ATTR(mmi_charging_enable, 0664, bat_mmi_chg_show, bat_mmi_chg_store);

static struct attribute *oplus_chg_bat_attrs[] = {
	&dev_attr_bat_chg_type.attr,
	&dev_attr_bat_fastchg_mode.attr,
	&dev_attr_bat_voocchg_ing.attr,
	&dev_attr_bat_supervooc_status.attr,
	&dev_attr_bat_notify_code.attr,
	&dev_attr_bat_cool_down.attr,
	&dev_attr_bat_current_now.attr,
	&dev_attr_bat_voltage_now.attr,
	&dev_attr_bat_temp.attr,
	&dev_attr_bat_capacity.attr,
	&dev_attr_bat_ui_soc.attr,
	&dev_attr_bat_authenticate.attr,
	&dev_attr_bat_battery_cc.attr,
	&dev_attr_bat_battery_fcc.attr,
	&dev_attr_bat_design_capacity.attr,
	&dev_attr_bat_battery_rm.attr,
	&dev_attr_bat_battery_soh.attr,
	&dev_attr_bat_bcc_current.attr,
	&dev_attr_bat_mmi_charging_enable.attr,
	&dev_attr_bat_short_c_in_idle.attr,
	&dev_attr_bat_short_c_update.attr,
	&dev_attr_bat_chg_wattage.attr,
	&dev_attr_bat_adapter_wattage.attr,
	&dev_attr_bat_vooc_project.attr,
	&dev_attr_bat_time_to_full_now.attr,
	NULL,
};
ATTRIBUTE_GROUPS(oplus_chg_bat);

#define CHG_USB_RO_ATTR(_name, _field) \
static ssize_t usb_##_name##_show(struct device *d, struct device_attribute *a, char *buf) \
{ \
	int v; \
	mutex_lock(&g_chg.lock); \
	v = g_chg._field; \
	mutex_unlock(&g_chg.lock); \
	return sysfs_emit(buf, "%d\n", v); \
} \
static struct device_attribute dev_attr_usb_##_name = \
	__ATTR(_name, 0444, usb_##_name##_show, NULL)

CHG_USB_RO_ATTR(chg_type, chg_type);
CHG_USB_RO_ATTR(usb_online, usb_online);
CHG_USB_RO_ATTR(voltage_now, usb_voltage_mv);
CHG_USB_RO_ATTR(current_now, usb_current_ma);
CHG_USB_RO_ATTR(otg_online, otg_online);
CHG_USB_RO_ATTR(pd_svooc, pd_svooc);
CHG_USB_RO_ATTR(adapter_wattage, adapter_wattage);
CHG_USB_RO_ATTR(chg_wattage, chg_wattage);
CHG_USB_RO_ATTR(fastchg_mode, fastchg_mode);

static struct attribute *oplus_chg_usb_attrs[] = {
	&dev_attr_usb_chg_type.attr,
	&dev_attr_usb_usb_online.attr,
	&dev_attr_usb_voltage_now.attr,
	&dev_attr_usb_current_now.attr,
	&dev_attr_usb_otg_online.attr,
	&dev_attr_usb_pd_svooc.attr,
	&dev_attr_usb_adapter_wattage.attr,
	&dev_attr_usb_chg_wattage.attr,
	&dev_attr_usb_fastchg_mode.attr,
	NULL,
};
ATTRIBUTE_GROUPS(oplus_chg_usb);

static int __init oplus_chg_sapphire_init(void)
{
	int ret;

	mutex_init(&g_chg.lock);
	g_chg.mmi_chg_enable = 1;
	g_chg.last_applied_ua = -1;
	g_chg.bat_auth = 1;
	g_chg.bat_soh = 100;
	/* Safe placeholders until qcom-qpnp-qg/qpnp-smb5 deliver first valid sample */
	g_chg.bat_present = 1;
	g_chg.bat_capacity = 50;
	g_chg.bat_voltage_mv = 3800;
	g_chg.bat_temp = 250;
	g_chg.bat_valid = false;
	g_chg.init_retries = 30;
	g_chg.readonly_mode = oplus_is_recovery_mode() || oplus_is_charger_mode();
	INIT_DELAYED_WORK(&g_chg.poll_work, oplus_chg_poll_fn);

	g_chg.cls = class_create("oplus_chg");
	if (IS_ERR(g_chg.cls)) {
		pr_err("failed to create oplus_chg class: %ld\n", PTR_ERR(g_chg.cls));
		return PTR_ERR(g_chg.cls);
	}

	g_chg.bat_dev = device_create_with_groups(g_chg.cls, NULL, MKDEV(0, 0),
						  NULL, oplus_chg_bat_groups,
						  "battery");
	if (IS_ERR(g_chg.bat_dev)) {
		pr_err("failed to create battery device: %ld\n", PTR_ERR(g_chg.bat_dev));
		class_destroy(g_chg.cls);
		return PTR_ERR(g_chg.bat_dev);
	}

	g_chg.usb_dev = device_create_with_groups(g_chg.cls, NULL, MKDEV(0, 0),
						  NULL, oplus_chg_usb_groups,
						  "usb");
	if (IS_ERR(g_chg.usb_dev)) {
		pr_err("failed to create usb device: %ld\n", PTR_ERR(g_chg.usb_dev));
		device_unregister(g_chg.bat_dev);
		class_destroy(g_chg.cls);
		return PTR_ERR(g_chg.usb_dev);
	}

	g_chg.psy_nb.notifier_call = oplus_chg_psy_cb;
	ret = power_supply_reg_notifier(&g_chg.psy_nb);
	if (ret)
		pr_err("power_supply_reg_notifier failed: %d\n", ret);

	/* Defer initial snapshot slightly so power_supply modules finish probing */
	schedule_delayed_work(&g_chg.poll_work, msecs_to_jiffies(2000));
	return 0;
}
late_initcall(oplus_chg_sapphire_init);

MODULE_DESCRIPTION("Oplus 33W SuperVOOC power_supply bridge for sapphire (SM6225)");
MODULE_LICENSE("GPL v2");
