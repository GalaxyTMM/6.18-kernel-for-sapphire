// SPDX-License-Identifier: GPL-2.0-only
/*
 * Hardware-safe Oplus 33W SuperVOOC bridge for Xiaomi Redmi Note 13 4G (sapphire).
 *
 * Verified live hardware mapping (sapphire_live_recon.txt):
 *   battery          -> pm7250b-smb5 (uV, uA NEG=discharge, tenths degC, uAh)
 *   bms              -> pm7250b-qg   (fallback only; current sign inverted)
 *   usb              -> pm7250b-smb5 (online, present, type=USB_PD, uV, uA)
 *   sc-cp-standalone -> sc8541@6a    (33W charge pump, mV, mA, degC)
 *   batt_verify      -> auth_battery / slg_verify (authentic=1)
 *   usb_temp         -> thermal_zone charge-therm-usr -> pm7250b-tz -> battery/temp
 *                       (explicitly skips unpopulated charger-therm-usr/conn-therm-usr
 *                        which return -40000 on sapphire!)
 *
 * Exposes /sys/class/oplus_chg/{battery,usb,common}/ without touching or
 * probing incompatible SM8550 controllers (no voocphy, no wireless, no foreign gauge).
 * Zero parasitic wakelocks: polls every 5s strictly while USB is online (or during
 * brief early-boot PSY probe retries) and stops completely when unplugged.
 */
#define pr_fmt(fmt) "oplus_chg: " fmt

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/device.h>
#include <linux/power_supply.h>
#include <linux/thermal.h>
#include <linux/workqueue.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/string.h>
#include <soc/oplus/boot/boot_mode.h>

#define OPLUS_CHG_POLL_MS		5000
#define OPLUS_CHG_DEFER_MS		1000
#define OPLUS_CHG_MAX_DEFER_RETRIES	30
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
	struct device *common_dev;
	struct delayed_work poll_work;
	struct notifier_block psy_nb;
	struct mutex lock;

	int usb_online;
	int usb_present;
	int otg_online;
	int otg_switch;
	int sc_online;
	int usb_type_raw;
	int chg_type;
	int fastchg_mode;
	int fastchg_status;
	int fast_chg_type;
	int voocchg_ing;
	int supervooc_status;
	int pd_svooc;
	int adapter_wattage;
	int chg_wattage;
	int usb_voltage_mv;
	int usb_current_ma;
	int usb_temp;		/* tenths of degC */
	int usb_status;
	int typec_cc_orientation;
	int water_detect_feature;

	int bat_status;
	int bat_health;
	int bat_present;
	int bat_capacity;
	int bat_voltage_mv;
	int bat_current_ma;	/* negative when discharging */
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
	int ship_mode;
	int bcc_current_ma;
	int last_applied_ua;
	int defer_retries;
	bool poll_active;
	bool readonly_mode;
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

static const char *status_to_str(int st)
{
	switch (st) {
	case POWER_SUPPLY_STATUS_CHARGING:
		return "Charging";
	case POWER_SUPPLY_STATUS_DISCHARGING:
		return "Discharging";
	case POWER_SUPPLY_STATUS_NOT_CHARGING:
		return "Not charging";
	case POWER_SUPPLY_STATUS_FULL:
		return "Full";
	default:
		return "Unknown";
	}
}

static const char *health_to_str(int h)
{
	switch (h) {
	case POWER_SUPPLY_HEALTH_GOOD:
		return "Good";
	case POWER_SUPPLY_HEALTH_OVERHEAT:
		return "Overheat";
	case POWER_SUPPLY_HEALTH_DEAD:
		return "Dead";
	case POWER_SUPPLY_HEALTH_OVERVOLTAGE:
		return "Over voltage";
	case POWER_SUPPLY_HEALTH_COLD:
		return "Cold";
	case POWER_SUPPLY_HEALTH_UNSPEC_FAILURE:
		return "Unspecified failure";
	default:
		return "Unknown";
	}
}

static const char *usb_type_to_str(int t)
{
	switch (t) {
	case POWER_SUPPLY_TYPE_USB:
		return "USB";
	case POWER_SUPPLY_TYPE_USB_DCP:
		return "USB_DCP";
	case POWER_SUPPLY_TYPE_USB_CDP:
		return "USB_CDP";
	case POWER_SUPPLY_TYPE_USB_PD:
	case POWER_SUPPLY_TYPE_USB_PD_DRP:
		return "USB_PD";
	default:
		return "Unknown";
	}
}

static int read_valid_usb_temp_dc(int fallback_dc)
{
	static const char * const tz_names[] = {
		"charge-therm-usr",
		"pm7250b-tz",
	};
	int i, mc = 0;

	for (i = 0; i < ARRAY_SIZE(tz_names); i++) {
		struct thermal_zone_device *tz;

		tz = thermal_zone_get_zone_by_name(tz_names[i]);
		if (IS_ERR_OR_NULL(tz))
			continue;
		if (thermal_zone_get_temp(tz, &mc) == 0 &&
		    mc > -30000 && mc < 120000)
			return mc / 100; /* mdegC -> tenths of degC */
	}
	return fallback_dc;
}

static int oplus_chg_temp_limit_ua(int temp_dc)
{
	/* Hardware-safe smooth 33W thermal curve (tenths of degC) */
	if (temp_dc < 0 || temp_dc >= 450)
		return 1000000;
	if (temp_dc >= 430)
		return 2000000;
	if (temp_dc >= 420)
		return 3200000;
	if (temp_dc >= 400)
		return 4000000;
	if (temp_dc >= 380)
		return 4900000;
	return OPLUS_CHG_HW_MAX_UA;
}

static int oplus_chg_cooldown_limit_ua(int level)
{
	static const int cd_table[OPLUS_CHG_COOL_DOWN_MAX + 1] = {
		6000000, 5500000, 5000000, 4600000, 4200000,
		3800000, 3400000, 3000000, 2700000, 2400000,
		2100000, 1800000, 1500000, 1200000, 1000000,
		800000, 500000,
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

static bool oplus_chg_refresh_locked(void)
{
	struct power_supply *bat_psy, *usb_psy, *cp_psy, *auth_psy, *bms_psy;
	int tmp = 0, usb_v_uv = 0, usb_i_ua = 0, bat_v_uv = 0, bat_i_ua = 0;
	int cp_online = 0, auth_ok = 1;
	bool got_bat = false, got_usb = false, pd_like, is_fast;
	u64 usb_mw = 0, bat_mw = 0, real_mw = 0;

	bat_psy = power_supply_get_by_name("battery");
	usb_psy = power_supply_get_by_name("usb");
	bms_psy = power_supply_get_by_name("bms");
	cp_psy = power_supply_get_by_name("sc-cp-standalone");
	auth_psy = power_supply_get_by_name("batt_verify");

	if (!IS_ERR_OR_NULL(usb_psy)) {
		got_usb = true;
		if (!psy_read_int(usb_psy, POWER_SUPPLY_PROP_ONLINE, &tmp))
			g_chg.usb_online = !!tmp;
		if (!psy_read_int(usb_psy, POWER_SUPPLY_PROP_PRESENT, &tmp))
			g_chg.usb_present = !!tmp;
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

	if (!IS_ERR_OR_NULL(cp_psy)) {
		if (!psy_read_int(cp_psy, POWER_SUPPLY_PROP_ONLINE, &tmp))
			cp_online = !!tmp;
		g_chg.sc_online = cp_online;
		power_supply_put(cp_psy);
	} else {
		g_chg.sc_online = 0;
	}

	if (!IS_ERR_OR_NULL(auth_psy)) {
		if (!psy_read_int(auth_psy, POWER_SUPPLY_PROP_AUTHENTIC, &tmp))
			auth_ok = !!tmp;
		power_supply_put(auth_psy);
	}
	g_chg.bat_auth = auth_ok;

	if (!IS_ERR_OR_NULL(bat_psy)) {
		got_bat = true;
		if (!psy_read_int(bat_psy, POWER_SUPPLY_PROP_STATUS, &tmp))
			g_chg.bat_status = tmp;
		if (!psy_read_int(bat_psy, POWER_SUPPLY_PROP_HEALTH, &tmp))
			g_chg.bat_health = tmp;
		if (!psy_read_int(bat_psy, POWER_SUPPLY_PROP_PRESENT, &tmp))
			g_chg.bat_present = !!tmp;
		if (!psy_read_int(bat_psy, POWER_SUPPLY_PROP_CAPACITY, &tmp))
			g_chg.bat_capacity = clamp(tmp, 0, 100);
		if (!psy_read_int(bat_psy, POWER_SUPPLY_PROP_VOLTAGE_NOW, &tmp))
			bat_v_uv = max(tmp, 0);
		if (!psy_read_int(bat_psy, POWER_SUPPLY_PROP_CURRENT_NOW, &tmp))
			bat_i_ua = tmp;
		else if (!IS_ERR_OR_NULL(bms_psy) &&
			 !psy_read_int(bms_psy, POWER_SUPPLY_PROP_CURRENT_NOW, &tmp))
			bat_i_ua = -tmp; /* qpnp,qg sign is inverted vs battery */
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

		g_chg.bat_voltage_mv = bat_v_uv / 1000;
		g_chg.bat_current_ma = bat_i_ua / 1000;
	}

	if (!IS_ERR_OR_NULL(bms_psy))
		power_supply_put(bms_psy);

	g_chg.usb_temp = read_valid_usb_temp_dc(g_chg.bat_temp);

	if (!g_chg.usb_online) {
		g_chg.chg_type = OPLUS_CHG_TYPE_UNKNOWN;
		g_chg.fast_chg_type = OPLUS_CHG_TYPE_UNKNOWN;
		g_chg.fastchg_mode = 0;
		g_chg.fastchg_status = 0;
		g_chg.voocchg_ing = 0;
		g_chg.supervooc_status = 0;
		g_chg.pd_svooc = 0;
		g_chg.adapter_wattage = 0;
		g_chg.chg_wattage = 0;
		g_chg.bcc_current_ma = 0;
		g_chg.usb_status = 0;
		g_chg.last_applied_ua = -1;
	} else {
		g_chg.usb_status = 1;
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
			g_chg.fast_chg_type = OPLUS_CHG_TYPE_SVOOC;
			g_chg.fastchg_mode = 1;
			g_chg.fastchg_status = 1;
			g_chg.voocchg_ing = 1;
			g_chg.supervooc_status = 1;
			g_chg.pd_svooc = 1;
			g_chg.adapter_wattage = 33;
			g_chg.bcc_current_ma = min(abs(g_chg.bat_current_ma), 6000);
		} else {
			g_chg.fast_chg_type = OPLUS_CHG_TYPE_UNKNOWN;
			g_chg.fastchg_mode = 0;
			g_chg.fastchg_status = 0;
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
			default:
				g_chg.chg_type = OPLUS_CHG_TYPE_DCP;
				break;
			}
		}

		oplus_chg_apply_throttle(bat_psy);
	}

	if (!IS_ERR_OR_NULL(bat_psy))
		power_supply_put(bat_psy);

	return got_bat && got_usb;
}

static void oplus_chg_poll_fn(struct work_struct *work)
{
	bool ready, keep_polling;
	unsigned int delay_ms = OPLUS_CHG_POLL_MS;

	mutex_lock(&g_chg.lock);
	ready = oplus_chg_refresh_locked();
	if (!ready && g_chg.defer_retries < OPLUS_CHG_MAX_DEFER_RETRIES) {
		g_chg.defer_retries++;
		keep_polling = true;
		delay_ms = OPLUS_CHG_DEFER_MS;
	} else {
		g_chg.defer_retries = ready ? 0 : g_chg.defer_retries;
		keep_polling = (g_chg.usb_online != 0);
	}
	g_chg.poll_active = keep_polling;
	mutex_unlock(&g_chg.lock);

	if (keep_polling)
		schedule_delayed_work(&g_chg.poll_work, msecs_to_jiffies(delay_ms));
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

/* ---- generic RO/RW attribute helpers ---- */
#define CHG_RO_ATTR(_pfx, _name, _field) \
static ssize_t _pfx##_##_name##_show(struct device *d, struct device_attribute *a, char *buf) \
{ \
	int v; \
	mutex_lock(&g_chg.lock); \
	v = g_chg._field; \
	mutex_unlock(&g_chg.lock); \
	return sysfs_emit(buf, "%d\n", v); \
} \
static struct device_attribute dev_attr_##_pfx##_##_name = \
	__ATTR(_name, 0444, _pfx##_##_name##_show, NULL)

static ssize_t chg_status_show(struct device *d, struct device_attribute *a, char *buf)
{
	int v;

	mutex_lock(&g_chg.lock);
	v = g_chg.bat_status;
	mutex_unlock(&g_chg.lock);
	return sysfs_emit(buf, "%s\n", status_to_str(v));
}
static struct device_attribute dev_attr_bat_status = __ATTR(status, 0444, chg_status_show, NULL);

static ssize_t chg_health_show(struct device *d, struct device_attribute *a, char *buf)
{
	int v;

	mutex_lock(&g_chg.lock);
	v = g_chg.bat_health;
	mutex_unlock(&g_chg.lock);
	return sysfs_emit(buf, "%s\n", health_to_str(v));
}
static struct device_attribute dev_attr_bat_health = __ATTR(health, 0444, chg_health_show, NULL);

static ssize_t chg_usb_type_show(struct device *d, struct device_attribute *a, char *buf)
{
	int v;

	mutex_lock(&g_chg.lock);
	v = g_chg.usb_type_raw;
	mutex_unlock(&g_chg.lock);
	return sysfs_emit(buf, "%s\n", usb_type_to_str(v));
}
static struct device_attribute dev_attr_usb_type = __ATTR(type, 0444, chg_usb_type_show, NULL);

static ssize_t chg_vooc_project_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "%d\n", OPLUS_CHG_VOOC_PROJECT_33W);
}
static struct device_attribute dev_attr_bat_vooc_project =
	__ATTR(vooc_project, 0444, chg_vooc_project_show, NULL);

static ssize_t chg_zero_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "0\n");
}
static struct device_attribute dev_attr_bat_short_c_in_idle =
	__ATTR(short_c_batt_in_idle, 0444, chg_zero_show, NULL);
static struct device_attribute dev_attr_bat_short_c_update =
	__ATTR(short_c_batt_update_change, 0444, chg_zero_show, NULL);

static ssize_t chg_cool_down_show(struct device *d, struct device_attribute *a, char *buf)
{
	int v;

	mutex_lock(&g_chg.lock);
	v = g_chg.cool_down;
	mutex_unlock(&g_chg.lock);
	return sysfs_emit(buf, "%d\n", v);
}

static ssize_t chg_cool_down_store(struct device *d, struct device_attribute *a,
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
	__ATTR(cool_down, 0664, chg_cool_down_show, chg_cool_down_store);
static struct device_attribute dev_attr_cmn_cool_down =
	__ATTR(cool_down, 0664, chg_cool_down_show, chg_cool_down_store);

static ssize_t chg_mmi_show(struct device *d, struct device_attribute *a, char *buf)
{
	int v;

	mutex_lock(&g_chg.lock);
	v = g_chg.mmi_chg_enable;
	mutex_unlock(&g_chg.lock);
	return sysfs_emit(buf, "%d\n", v);
}

static ssize_t chg_mmi_store(struct device *d, struct device_attribute *a,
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
	__ATTR(mmi_charging_enable, 0664, chg_mmi_show, chg_mmi_store);
static struct device_attribute dev_attr_cmn_mmi_charging_enable =
	__ATTR(mmi_charging_enable, 0664, chg_mmi_show, chg_mmi_store);

static ssize_t chg_notify_show(struct device *d, struct device_attribute *a, char *buf)
{
	int v;

	mutex_lock(&g_chg.lock);
	v = g_chg.notify_code;
	mutex_unlock(&g_chg.lock);
	return sysfs_emit(buf, "%d\n", v);
}

static ssize_t chg_notify_store(struct device *d, struct device_attribute *a,
				const char *buf, size_t count)
{
	int val;

	if (!kstrtoint(buf, 0, &val)) {
		mutex_lock(&g_chg.lock);
		g_chg.notify_code = val;
		mutex_unlock(&g_chg.lock);
	}
	return count;
}
static struct device_attribute dev_attr_bat_notify_code =
	__ATTR(notify_code, 0664, chg_notify_show, chg_notify_store);
static struct device_attribute dev_attr_bat_battery_notify_code =
	__ATTR(battery_notify_code, 0664, chg_notify_show, chg_notify_store);
static struct device_attribute dev_attr_cmn_notify_code =
	__ATTR(notify_code, 0664, chg_notify_show, chg_notify_store);

static ssize_t chg_ship_mode_show(struct device *d, struct device_attribute *a, char *buf)
{
	int v;

	mutex_lock(&g_chg.lock);
	v = g_chg.ship_mode;
	mutex_unlock(&g_chg.lock);
	return sysfs_emit(buf, "%d\n", v);
}

static ssize_t chg_ship_mode_store(struct device *d, struct device_attribute *a,
				   const char *buf, size_t count)
{
	int val;

	if (!kstrtoint(buf, 0, &val)) {
		mutex_lock(&g_chg.lock);
		g_chg.ship_mode = !!val;
		mutex_unlock(&g_chg.lock);
		if (val)
			pr_warn("ship_mode write ignored in proxy bridge for safety\n");
	}
	return count;
}
static struct device_attribute dev_attr_bat_ship_mode =
	__ATTR(ship_mode, 0664, chg_ship_mode_show, chg_ship_mode_store);
static struct device_attribute dev_attr_cmn_ship_mode =
	__ATTR(ship_mode, 0664, chg_ship_mode_show, chg_ship_mode_store);

static ssize_t usb_otg_switch_show(struct device *d, struct device_attribute *a, char *buf)
{
	int v;

	mutex_lock(&g_chg.lock);
	v = g_chg.otg_switch;
	mutex_unlock(&g_chg.lock);
	return sysfs_emit(buf, "%d\n", v);
}

static ssize_t usb_otg_switch_store(struct device *d, struct device_attribute *a,
				    const char *buf, size_t count)
{
	int val;

	if (!kstrtoint(buf, 0, &val)) {
		mutex_lock(&g_chg.lock);
		g_chg.otg_switch = !!val;
		mutex_unlock(&g_chg.lock);
	}
	return count;
}
static struct device_attribute dev_attr_usb_otg_switch =
	__ATTR(otg_switch, 0664, usb_otg_switch_show, usb_otg_switch_store);

static ssize_t usb_water_show(struct device *d, struct device_attribute *a, char *buf)
{
	int v;

	mutex_lock(&g_chg.lock);
	v = g_chg.water_detect_feature;
	mutex_unlock(&g_chg.lock);
	return sysfs_emit(buf, "%d\n", v);
}

static ssize_t usb_water_store(struct device *d, struct device_attribute *a,
			       const char *buf, size_t count)
{
	int val;

	if (!kstrtoint(buf, 0, &val)) {
		mutex_lock(&g_chg.lock);
		g_chg.water_detect_feature = !!val;
		mutex_unlock(&g_chg.lock);
	}
	return count;
}
static struct device_attribute dev_attr_usb_water_detect_feature =
	__ATTR(water_detect_feature, 0664, usb_water_show, usb_water_store);

/* Battery RO attributes */
CHG_RO_ATTR(bat, present, bat_present);
CHG_RO_ATTR(bat, online, usb_online);
CHG_RO_ATTR(bat, chg_type, chg_type);
CHG_RO_ATTR(bat, fast_chg_type, fast_chg_type);
CHG_RO_ATTR(bat, fastchg_mode, fastchg_mode);
CHG_RO_ATTR(bat, fastchg_status, fastchg_status);
CHG_RO_ATTR(bat, voocchg_ing, voocchg_ing);
CHG_RO_ATTR(bat, supervooc_status, supervooc_status);
CHG_RO_ATTR(bat, current_now, bat_current_ma);
CHG_RO_ATTR(bat, voltage_now, bat_voltage_mv);
CHG_RO_ATTR(bat, temp, bat_temp);
CHG_RO_ATTR(bat, batt_temp, bat_temp);
CHG_RO_ATTR(bat, usb_temp, usb_temp);
CHG_RO_ATTR(bat, capacity, bat_capacity);
CHG_RO_ATTR(bat, ui_soc, bat_capacity);
CHG_RO_ATTR(bat, authenticate, bat_auth);
CHG_RO_ATTR(bat, cycle_count, bat_cc);
CHG_RO_ATTR(bat, battery_cc, bat_cc);
CHG_RO_ATTR(bat, charge_full, bat_fcc_mah);
CHG_RO_ATTR(bat, battery_fcc, bat_fcc_mah);
CHG_RO_ATTR(bat, batt_fcc, bat_fcc_mah);
CHG_RO_ATTR(bat, charge_full_design, bat_design_cap_mah);
CHG_RO_ATTR(bat, design_capacity, bat_design_cap_mah);
CHG_RO_ATTR(bat, battery_rm, bat_rm_mah);
CHG_RO_ATTR(bat, batt_rm, bat_rm_mah);
CHG_RO_ATTR(bat, battery_soh, bat_soh);
CHG_RO_ATTR(bat, bcc_current, bcc_current_ma);
CHG_RO_ATTR(bat, chg_wattage, chg_wattage);
CHG_RO_ATTR(bat, charge_wattage, chg_wattage);
CHG_RO_ATTR(bat, adapter_wattage, adapter_wattage);
CHG_RO_ATTR(bat, time_to_full_now, bat_ttf_sec);

static struct attribute *oplus_chg_bat_attrs[] = {
	&dev_attr_bat_status.attr,
	&dev_attr_bat_health.attr,
	&dev_attr_bat_present.attr,
	&dev_attr_bat_online.attr,
	&dev_attr_bat_chg_type.attr,
	&dev_attr_bat_fast_chg_type.attr,
	&dev_attr_bat_fastchg_mode.attr,
	&dev_attr_bat_fastchg_status.attr,
	&dev_attr_bat_voocchg_ing.attr,
	&dev_attr_bat_supervooc_status.attr,
	&dev_attr_bat_notify_code.attr,
	&dev_attr_bat_battery_notify_code.attr,
	&dev_attr_bat_cool_down.attr,
	&dev_attr_bat_current_now.attr,
	&dev_attr_bat_voltage_now.attr,
	&dev_attr_bat_temp.attr,
	&dev_attr_bat_batt_temp.attr,
	&dev_attr_bat_usb_temp.attr,
	&dev_attr_bat_capacity.attr,
	&dev_attr_bat_ui_soc.attr,
	&dev_attr_bat_authenticate.attr,
	&dev_attr_bat_cycle_count.attr,
	&dev_attr_bat_battery_cc.attr,
	&dev_attr_bat_charge_full.attr,
	&dev_attr_bat_battery_fcc.attr,
	&dev_attr_bat_batt_fcc.attr,
	&dev_attr_bat_charge_full_design.attr,
	&dev_attr_bat_design_capacity.attr,
	&dev_attr_bat_battery_rm.attr,
	&dev_attr_bat_batt_rm.attr,
	&dev_attr_bat_battery_soh.attr,
	&dev_attr_bat_bcc_current.attr,
	&dev_attr_bat_mmi_charging_enable.attr,
	&dev_attr_bat_ship_mode.attr,
	&dev_attr_bat_short_c_in_idle.attr,
	&dev_attr_bat_short_c_update.attr,
	&dev_attr_bat_chg_wattage.attr,
	&dev_attr_bat_charge_wattage.attr,
	&dev_attr_bat_adapter_wattage.attr,
	&dev_attr_bat_vooc_project.attr,
	&dev_attr_bat_time_to_full_now.attr,
	NULL,
};
ATTRIBUTE_GROUPS(oplus_chg_bat);

/* USB RO attributes */
CHG_RO_ATTR(usb, present, usb_present);
CHG_RO_ATTR(usb, online, usb_online);
CHG_RO_ATTR(usb, usb_online, usb_online);
CHG_RO_ATTR(usb, chg_type, chg_type);
CHG_RO_ATTR(usb, fast_chg_type, fast_chg_type);
CHG_RO_ATTR(usb, fastchg_mode, fastchg_mode);
CHG_RO_ATTR(usb, fastchg_status, fastchg_status);
CHG_RO_ATTR(usb, voltage_now, usb_voltage_mv);
CHG_RO_ATTR(usb, current_now, usb_current_ma);
CHG_RO_ATTR(usb, otg_online, otg_online);
CHG_RO_ATTR(usb, pd_svooc, pd_svooc);
CHG_RO_ATTR(usb, adapter_wattage, adapter_wattage);
CHG_RO_ATTR(usb, chg_wattage, chg_wattage);
CHG_RO_ATTR(usb, charge_wattage, chg_wattage);
CHG_RO_ATTR(usb, usb_temp, usb_temp);
CHG_RO_ATTR(usb, usb_status, usb_status);
CHG_RO_ATTR(usb, typec_cc_orientation, typec_cc_orientation);

static struct attribute *oplus_chg_usb_attrs[] = {
	&dev_attr_usb_present.attr,
	&dev_attr_usb_online.attr,
	&dev_attr_usb_usb_online.attr,
	&dev_attr_usb_type.attr,
	&dev_attr_usb_chg_type.attr,
	&dev_attr_usb_fast_chg_type.attr,
	&dev_attr_usb_fastchg_mode.attr,
	&dev_attr_usb_fastchg_status.attr,
	&dev_attr_usb_voltage_now.attr,
	&dev_attr_usb_current_now.attr,
	&dev_attr_usb_otg_online.attr,
	&dev_attr_usb_otg_switch.attr,
	&dev_attr_usb_pd_svooc.attr,
	&dev_attr_usb_adapter_wattage.attr,
	&dev_attr_usb_chg_wattage.attr,
	&dev_attr_usb_charge_wattage.attr,
	&dev_attr_usb_usb_temp.attr,
	&dev_attr_usb_usb_status.attr,
	&dev_attr_usb_typec_cc_orientation.attr,
	&dev_attr_usb_water_detect_feature.attr,
	NULL,
};
ATTRIBUTE_GROUPS(oplus_chg_usb);

/* Common RO attributes */
CHG_RO_ATTR(cmn, chg_type, chg_type);
CHG_RO_ATTR(cmn, fast_chg_type, fast_chg_type);
CHG_RO_ATTR(cmn, fastchg_status, fastchg_status);
CHG_RO_ATTR(cmn, voocchg_ing, voocchg_ing);
CHG_RO_ATTR(cmn, charge_wattage, chg_wattage);
CHG_RO_ATTR(cmn, usb_temp, usb_temp);
CHG_RO_ATTR(cmn, authenticate, bat_auth);
CHG_RO_ATTR(cmn, batt_rm, bat_rm_mah);
CHG_RO_ATTR(cmn, batt_fcc, bat_fcc_mah);
CHG_RO_ATTR(cmn, batt_temp, bat_temp);

static struct attribute *oplus_chg_common_attrs[] = {
	&dev_attr_cmn_chg_type.attr,
	&dev_attr_cmn_fast_chg_type.attr,
	&dev_attr_cmn_fastchg_status.attr,
	&dev_attr_cmn_voocchg_ing.attr,
	&dev_attr_cmn_charge_wattage.attr,
	&dev_attr_cmn_cool_down.attr,
	&dev_attr_cmn_mmi_charging_enable.attr,
	&dev_attr_cmn_usb_temp.attr,
	&dev_attr_cmn_notify_code.attr,
	&dev_attr_cmn_ship_mode.attr,
	&dev_attr_cmn_authenticate.attr,
	&dev_attr_cmn_batt_rm.attr,
	&dev_attr_cmn_batt_fcc.attr,
	&dev_attr_cmn_batt_temp.attr,
	NULL,
};
ATTRIBUTE_GROUPS(oplus_chg_common);

static int __init oplus_chg_sapphire_init(void)
{
	int ret;

	mutex_init(&g_chg.lock);
	g_chg.mmi_chg_enable = 1;
	g_chg.last_applied_ua = -1;
	g_chg.bat_auth = 1;
	g_chg.bat_soh = 100;
	g_chg.bat_health = POWER_SUPPLY_HEALTH_GOOD;
	g_chg.bat_status = POWER_SUPPLY_STATUS_UNKNOWN;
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

	g_chg.common_dev = device_create_with_groups(g_chg.cls, NULL, MKDEV(0, 0),
						     NULL, oplus_chg_common_groups,
						     "common");
	if (IS_ERR(g_chg.common_dev)) {
		pr_err("failed to create common device: %ld\n", PTR_ERR(g_chg.common_dev));
		device_unregister(g_chg.usb_dev);
		device_unregister(g_chg.bat_dev);
		class_destroy(g_chg.cls);
		return PTR_ERR(g_chg.common_dev);
	}

	g_chg.psy_nb.notifier_call = oplus_chg_psy_cb;
	ret = power_supply_reg_notifier(&g_chg.psy_nb);
	if (ret)
		pr_err("power_supply_reg_notifier failed: %d\n", ret);

	schedule_delayed_work(&g_chg.poll_work, msecs_to_jiffies(2000));
	return 0;
}
late_initcall(oplus_chg_sapphire_init);

MODULE_DESCRIPTION("Oplus 33W SuperVOOC power_supply bridge for sapphire (SM6225)");
MODULE_LICENSE("GPL v2");
