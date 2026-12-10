// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm SMB1396 divide-by-2 charge pump pair (main + secondary), as used
 * on the Lenovo Tab P12 Pro (TB-Q706F) next to the PM8150B charger.
 *
 * Register layout and the enable sequence follow the GPL vendor driver
 * smb1398-charger.c (msm-4.19); this is a minimal, standalone driver: no
 * pmic-voter, no interrupt mux (the status registers are polled while the
 * pump is on).
 *
 * Safety first, because the pump output is tied straight to the battery:
 *  - probe only reads; nothing is written until the pump is enabled,
 *  - enabling is refused unless the module parameter allow_enable is set,
 *  - the input current limit is clamped to max_ilim_ua (default 2 A total),
 *  - the pump is switched off on any fault, above cutoff_soc, outside the
 *    battery temperature window, on suspend, shutdown and unbind.
 *
 * The policy that asks the USB-PD PPS source for 2 x VBAT is not here; this
 * driver only exposes the pump as a power supply:
 *   online (rw)               pump switching (both chips as needed)
 *   input_current_limit (rw)  total input current limit (ILIM)
 *   status, health            from the pump status registers
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/workqueue.h>

#define SMB_REVID_REV4			0x0103
#define SMB_REVID_TYPE			0x0104
#define SMB_REVID_SUBTYPE		0x0105

#define SMB_PERPH0_REVISION4		0x2603
#define SMB_INPUT_STATUS		0x2609
#define  SMB_INPUT_USB_IN		BIT(1)
#define SMB_PERPH0_INT_RT_STS		0x2610
#define  SMB_USB_IN_OVLO_STS		BIT(7)
#define  SMB_USB_IN_UVLO_STS		BIT(5)
#define  SMB_DIV2_IREV_LATCH_STS	BIT(3)
#define  SMB_TEMP_SHUTDOWN_STS		BIT(1)
#define  SMB_CFLY_HARD_FAULT_STS	BIT(0)
#define SMB_MISC_SL_SWITCH_EN		0x2631
#define  SMB_EN_SLAVE			BIT(1)
#define  SMB_EN_SWITCHER		BIT(0)
#define SMB_MISC_DIV2_3LVL_CTRL		0x2632
#define SMB_MISC_CFG0			0x2634
#define  SMB_SW_EN_SWITCHER		BIT(3)
#define  SMB_CFG_DIS_FPF_IREV		BIT(1)
#define SMB_MISC_CFG1			0x2635
#define  SMB_OP_MODE_COMBO		0x02
#define SMB_MISC_CFG2			0x2636
#define  SMB_CFG_TEMP_PIN_ITEMP		BIT(1)
#define SMB_NOLOCK_SPARE		0x2637
#define  SMB_DIV2_WIN_UV_SEL		BIT(4)
#define SMB_MODE_STATUS			0x2641
#define  SMB_SMB_EN			BIT(7)
#define  SMB_PRE_EN_DCDC		BIT(6)
#define  SMB_DIV2_EN_SLAVE		BIT(5)
#define SMB_SWITCHER_OFF_WIN		0x2642
#define SMB_SWITCHER_OFF_VIN		0x2643
#define  SMB_OFF_USB_IN_OVLO		BIT(3)
#define  SMB_OFF_USB_IN_UVLO		BIT(1)
#define SMB_SWITCHER_OFF_FAULT		0x2644
#define  SMB_OFF_DIV2_IREV_LATCH	BIT(2)
#define  SMB_OFF_TEMP_SHDWN		BIT(1)
#define  SMB_OFF_CFLY_HARD_FAULT	BIT(0)
#define SMB_DIV2_PROTECTION		0x2656
#define  SMB_DIV2_WIN_OV_SEL		GENMASK(1, 0)
#define  SMB_WIN_OV_500_MV		3
#define SMB_IIN_SS_DAC_TARGET		0x2669
#define  SMB_IIN_SS_DAC_MASK		GENMASK(6, 0)
#define  SMB_IIN_STEP_UA		50000
#define SMB_PERPH0_DIV2_REF_CFG		0x2671
#define  SMB_CFG_IREV_REF		BIT(2)
#define SMB_PERPH0_CFG_SDCDC		0x267a
#define  SMB_EN_WIN_UV			BIT(7)
#define SMB_PERPH0_SSUPPLY_CFG0		0x2682
#define  SMB_EN_HV_OV_OPTION2		BIT(7)
#define  SMB_EN_MV_OV_OPTION2		BIT(5)
#define SMB_SSUPLY_TEMP_CTRL		0x2683
#define  SMB_SEL_OUT_TEMP_MAX		GENMASK(7, 5)
#define  SMB_SEL_OUT_HIGHZ		0
#define  SMB_SEL_OUT_VTEMP		1
#define SMB_PERPH1_INT_RT_STS		0x2710
#define  SMB_DIV2_WIN_OV_STS		BIT(7)
#define  SMB_DIV2_WIN_UV_STS		BIT(6)
#define  SMB_DIV2_ILIM_STS		BIT(5)
#define SMB_PERPH1_LOCK_SPARE		0x27c3
#define  SMB_CFG_LOCK_SPARE1		GENMASK(7, 6)
#define  SMB_OVP_14V			1

/* Vendor: ILIM is programmed 5 % above the requested input current. */
#define SMB_ILIM_CFG_PCT		105
#define SMB_ILIM_MAX_ONE_UA		5000000
#define SMB_ILIM_MIN_UA			750000	/* stock DT div2-cp-min-ilim */
#define SMB_ABS_MAX_ILIM_UA		4000000	/* this driver, both pumps */
#define SMB_POLL_MS			1000

static bool allow_enable;
module_param(allow_enable, bool, 0644);
MODULE_PARM_DESC(allow_enable, "Allow switching the charge pump on (default: N)");

static unsigned int max_ilim_ua = 2000000;
module_param(max_ilim_ua, uint, 0644);
MODULE_PARM_DESC(max_ilim_ua, "Total input current limit cap in uA (default 2000000, at most 4000000)");

static unsigned int cutoff_soc = 85;
module_param(cutoff_soc, uint, 0644);
MODULE_PARM_DESC(cutoff_soc, "Battery capacity at which the pump is switched off (default 85, as stock)");

static int batt_temp_min = 150, batt_temp_max = 450;	/* 0.1 degC */
module_param(batt_temp_min, int, 0644);
module_param(batt_temp_max, int, 0644);
MODULE_PARM_DESC(batt_temp_min, "Lowest battery temperature for the pump, 0.1 degC (default 150)");
MODULE_PARM_DESC(batt_temp_max, "Highest battery temperature for the pump, 0.1 degC (default 450)");

struct smb1396 {
	struct device *dev;
	struct regmap *main;
	struct regmap *sec;		/* NULL: no secondary pump */
	struct power_supply *psy;
	struct power_supply *battery;	/* optional, from DT */
	struct delayed_work poll_work;
	struct mutex lock;		/* enabled, ilim_ua, hw_ready */
	bool enabled;
	bool hw_ready;
	bool sec_on;
	unsigned int ilim_ua;		/* requested total input current */
	int health;
	const char *off_reason;
};

static const struct regmap_config smb1396_regmap_config = {
	.reg_bits = 16,
	.val_bits = 8,
	.max_register = 0x27ff,
};

static int smb1396_hw_init_one(struct smb1396 *smb, struct regmap *map,
			       bool is_main)
{
	unsigned int rev;
	int ret;

	/* OVP: SMB1396 rev 3+ (vendor _smb1398_update_ovp) */
	ret = regmap_read(map, SMB_PERPH0_REVISION4, &rev);
	if (ret)
		return ret;
	if (rev > 2) {
		ret = regmap_update_bits(map, SMB_PERPH0_SSUPPLY_CFG0,
					 SMB_EN_HV_OV_OPTION2 | SMB_EN_MV_OV_OPTION2,
					 SMB_EN_HV_OV_OPTION2);
		if (!ret)
			ret = regmap_update_bits(map, SMB_PERPH1_LOCK_SPARE,
						 SMB_CFG_LOCK_SPARE1,
						 FIELD_PREP(SMB_CFG_LOCK_SPARE1,
							    SMB_OVP_14V));
		if (ret)
			return ret;
	}

	/* Window (Vin/2 - Vout) UV level 10 mV */
	ret = regmap_update_bits(map, SMB_NOLOCK_SPARE, SMB_DIV2_WIN_UV_SEL, 0);
	if (ret)
		return ret;

	/* Temperature pin: Vtemp on the main pump, high-Z on the secondary */
	ret = regmap_update_bits(map, SMB_SSUPLY_TEMP_CTRL, SMB_SEL_OUT_TEMP_MAX,
				 FIELD_PREP(SMB_SEL_OUT_TEMP_MAX,
					    is_main ? SMB_SEL_OUT_VTEMP :
						      SMB_SEL_OUT_HIGHZ));
	if (!ret)
		ret = regmap_update_bits(map, SMB_MISC_CFG2,
					 SMB_CFG_TEMP_PIN_ITEMP, 0);
	if (ret)
		return ret;

	if (is_main) {
		/* Window OV 500 mV, IREV threshold 200 mA */
		ret = regmap_update_bits(map, SMB_DIV2_PROTECTION,
					 SMB_DIV2_WIN_OV_SEL, SMB_WIN_OV_500_MV);
		if (!ret)
			ret = regmap_update_bits(map, SMB_PERPH0_DIV2_REF_CFG,
						 SMB_CFG_IREV_REF, 0);
		/* DIV2 charge pump, combo operating mode */
		if (!ret)
			ret = regmap_write(map, SMB_MISC_DIV2_3LVL_CTRL, 0x04);
		if (!ret)
			ret = regmap_write(map, SMB_MISC_CFG1, SMB_OP_MODE_COMBO);
		/* Keep the FP FET on during IREV */
		if (!ret)
			ret = regmap_update_bits(map, SMB_MISC_CFG0,
						 SMB_CFG_DIS_FPF_IREV, 0);
	} else {
		/* Else the secondary may stay off on WIN_UV until high current */
		ret = regmap_update_bits(map, SMB_PERPH0_CFG_SDCDC,
					 SMB_EN_WIN_UV, 0);
	}
	if (ret)
		return ret;

	/* Switcher enable by register */
	return regmap_update_bits(map, SMB_MISC_CFG0, SMB_SW_EN_SWITCHER,
				  SMB_SW_EN_SWITCHER);
}

static int smb1396_set_ilim(struct regmap *map, unsigned int ua)
{
	ua = min(ua, SMB_ILIM_MAX_ONE_UA);

	return regmap_update_bits(map, SMB_IIN_SS_DAC_TARGET,
				  SMB_IIN_SS_DAC_MASK, ua / SMB_IIN_STEP_UA);
}

/* Called with smb->lock held. */
static void smb1396_switch_off(struct smb1396 *smb, const char *why)
{
	if (smb->sec)
		regmap_update_bits(smb->sec, SMB_MISC_SL_SWITCH_EN,
				   SMB_EN_SWITCHER, 0);
	regmap_update_bits(smb->main, SMB_MISC_SL_SWITCH_EN,
			   SMB_EN_SWITCHER | SMB_EN_SLAVE, 0);

	if (smb->enabled)
		dev_info(smb->dev, "charge pump off: %s\n", why);
	smb->enabled = false;
	smb->sec_on = false;
	smb->off_reason = why;
}

/* Returns NULL when the battery allows the pump, else the reason. */
static const char *smb1396_battery_veto(struct smb1396 *smb)
{
	union power_supply_propval val;

	if (!smb->battery)
		return NULL;

	if (!power_supply_get_property(smb->battery,
				       POWER_SUPPLY_PROP_CAPACITY, &val) &&
	    val.intval >= cutoff_soc)
		return "battery capacity at cutoff";

	if (!power_supply_get_property(smb->battery,
				       POWER_SUPPLY_PROP_TEMP, &val) &&
	    (val.intval < batt_temp_min || val.intval > batt_temp_max))
		return "battery temperature out of range";

	return NULL;
}

/* Called with smb->lock held, smb->enabled true. */
static int smb1396_apply(struct smb1396 *smb)
{
	unsigned int ilim = smb->ilim_ua * SMB_ILIM_CFG_PCT / 100;
	bool use_sec = smb->sec && ilim >= 2 * SMB_ILIM_MIN_UA;
	int ret;

	if (use_sec) {
		ret = smb1396_set_ilim(smb->sec, ilim / 2);
		if (!ret)
			ret = smb1396_set_ilim(smb->main, ilim / 2);
	} else {
		ret = smb1396_set_ilim(smb->main, ilim);
	}
	if (ret)
		return ret;

	ret = regmap_update_bits(smb->main, SMB_MISC_SL_SWITCH_EN,
				 SMB_EN_SWITCHER | SMB_EN_SLAVE,
				 SMB_EN_SWITCHER | (use_sec ? SMB_EN_SLAVE : 0));
	if (!ret && smb->sec)
		ret = regmap_update_bits(smb->sec, SMB_MISC_SL_SWITCH_EN,
					 SMB_EN_SWITCHER,
					 use_sec ? SMB_EN_SWITCHER : 0);
	if (!ret)
		smb->sec_on = use_sec;

	return ret;
}

static int smb1396_enable(struct smb1396 *smb, bool on)
{
	const char *veto;
	int ret = 0;

	guard(mutex)(&smb->lock);

	if (!on) {
		smb1396_switch_off(smb, "requested");
		return 0;
	}

	if (!allow_enable)
		return -EPERM;
	if (smb->ilim_ua < SMB_ILIM_MIN_UA)
		return -EINVAL;
	veto = smb1396_battery_veto(smb);
	if (veto) {
		dev_info(smb->dev, "not enabling: %s\n", veto);
		return -EBUSY;
	}

	if (!smb->hw_ready) {
		ret = smb1396_hw_init_one(smb, smb->main, true);
		if (!ret && smb->sec)
			ret = smb1396_hw_init_one(smb, smb->sec, false);
		if (ret)
			return ret;
		smb->hw_ready = true;
	}

	smb->enabled = true;
	ret = smb1396_apply(smb);
	if (ret) {
		smb1396_switch_off(smb, "write error");
		return ret;
	}

	dev_info(smb->dev, "charge pump on, ILIM %u mA%s\n",
		 smb->ilim_ua / 1000, smb->sec_on ? " (both pumps)" : "");
	smb->off_reason = NULL;
	mod_delayed_work(system_wq, &smb->poll_work,
			 msecs_to_jiffies(SMB_POLL_MS));

	return 0;
}

static int smb1396_read_faults(struct regmap *map, unsigned int *sts0,
			       unsigned int *sts1, unsigned int *off)
{
	int ret;

	ret = regmap_read(map, SMB_PERPH0_INT_RT_STS, sts0);
	if (!ret)
		ret = regmap_read(map, SMB_PERPH1_INT_RT_STS, sts1);
	if (!ret)
		ret = regmap_read(map, SMB_SWITCHER_OFF_FAULT, off);

	return ret;
}

static void smb1396_poll(struct work_struct *work)
{
	struct smb1396 *smb = container_of(to_delayed_work(work),
					   struct smb1396, poll_work);
	unsigned int sts0, sts1, off;
	const char *why = NULL;
	int health = POWER_SUPPLY_HEALTH_GOOD;

	guard(mutex)(&smb->lock);

	if (!smb->enabled)
		return;

	if (smb1396_read_faults(smb->main, &sts0, &sts1, &off)) {
		why = "status read error";
	} else if ((sts0 & SMB_TEMP_SHUTDOWN_STS) ||
		   (off & SMB_OFF_TEMP_SHDWN)) {
		why = "thermal shutdown";
		health = POWER_SUPPLY_HEALTH_OVERHEAT;
	} else if (sts0 & SMB_USB_IN_OVLO_STS) {
		why = "input over-voltage";
		health = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
	} else if ((sts0 & SMB_CFLY_HARD_FAULT_STS) ||
		   (off & SMB_OFF_CFLY_HARD_FAULT)) {
		why = "flying capacitor fault";
		health = POWER_SUPPLY_HEALTH_UNSPEC_FAILURE;
	} else if (sts1 & SMB_DIV2_WIN_OV_STS) {
		why = "input above the div2 window";
		health = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
	} else if ((sts0 & SMB_DIV2_IREV_LATCH_STS) ||
		   (off & SMB_OFF_DIV2_IREV_LATCH)) {
		why = "reverse current";
	} else {
		why = smb1396_battery_veto(smb);
	}

	if (smb->sec && !why && smb->sec_on &&
	    !smb1396_read_faults(smb->sec, &sts0, &sts1, &off) &&
	    ((sts0 & SMB_TEMP_SHUTDOWN_STS) || (off & SMB_OFF_TEMP_SHDWN))) {
		why = "secondary thermal shutdown";
		health = POWER_SUPPLY_HEALTH_OVERHEAT;
	}

	smb->health = health;
	if (why) {
		smb1396_switch_off(smb, why);
		power_supply_changed(smb->psy);
		return;
	}

	schedule_delayed_work(&smb->poll_work, msecs_to_jiffies(SMB_POLL_MS));
}

static const enum power_supply_property smb1396_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
	POWER_SUPPLY_PROP_MODEL_NAME,
};

static int smb1396_get_prop(struct power_supply *psy,
			    enum power_supply_property psp,
			    union power_supply_propval *val)
{
	struct smb1396 *smb = power_supply_get_drvdata(psy);
	unsigned int mode;
	int ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = smb->enabled;
		return 0;
	case POWER_SUPPLY_PROP_STATUS:
		ret = regmap_read(smb->main, SMB_MODE_STATUS, &mode);
		if (ret)
			return ret;
		val->intval = smb->enabled && (mode & SMB_PRE_EN_DCDC) ?
			      POWER_SUPPLY_STATUS_CHARGING :
			      POWER_SUPPLY_STATUS_NOT_CHARGING;
		return 0;
	case POWER_SUPPLY_PROP_HEALTH:
		val->intval = smb->health;
		return 0;
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		val->intval = smb->ilim_ua;
		return 0;
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = smb->sec ? "SMB1396 x2" : "SMB1396";
		return 0;
	default:
		return -EINVAL;
	}
}

static int smb1396_set_prop(struct power_supply *psy,
			    enum power_supply_property psp,
			    const union power_supply_propval *val)
{
	struct smb1396 *smb = power_supply_get_drvdata(psy);
	unsigned int cap = min_t(unsigned int, max_ilim_ua, SMB_ABS_MAX_ILIM_UA);
	int ret = 0;

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		return smb1396_enable(smb, val->intval);
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		if (val->intval < 0)
			return -EINVAL;
		scoped_guard(mutex, &smb->lock) {
			smb->ilim_ua = min_t(unsigned int, val->intval, cap);
			if (smb->enabled) {
				if (smb->ilim_ua < SMB_ILIM_MIN_UA)
					smb1396_switch_off(smb, "ILIM below minimum");
				else
					ret = smb1396_apply(smb);
			}
		}
		return ret;
	default:
		return -EINVAL;
	}
}

static int smb1396_writeable(struct power_supply *psy,
			     enum power_supply_property psp)
{
	return psp == POWER_SUPPLY_PROP_ONLINE ||
	       psp == POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT;
}

/*
 * Raw status for the PPS policy: one line "key=value" per flag, from the main
 * pump (window under/over-voltage, input current limit, switcher running,
 * input UVLO/OVLO) plus the reason of the last switch-off.
 */
static ssize_t pump_status_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct smb1396 *smb = dev_get_drvdata(dev->parent);
	unsigned int sts0, sts1, mode, vin;
	int ret;

	ret = regmap_read(smb->main, SMB_PERPH0_INT_RT_STS, &sts0);
	if (!ret)
		ret = regmap_read(smb->main, SMB_PERPH1_INT_RT_STS, &sts1);
	if (!ret)
		ret = regmap_read(smb->main, SMB_MODE_STATUS, &mode);
	if (!ret)
		ret = regmap_read(smb->main, SMB_SWITCHER_OFF_VIN, &vin);
	if (ret)
		return ret;

	return sysfs_emit(buf,
			  "enabled=%d\nswitching=%d\nsecondary=%d\nwin_uv=%d\nwin_ov=%d\nilim=%d\nvin_uv=%d\nvin_ov=%d\noff_reason=%s\n",
			  smb->enabled, !!(mode & SMB_PRE_EN_DCDC), smb->sec_on,
			  !!(sts1 & SMB_DIV2_WIN_UV_STS),
			  !!(sts1 & SMB_DIV2_WIN_OV_STS),
			  !!(sts1 & SMB_DIV2_ILIM_STS),
			  !!(sts0 & SMB_USB_IN_UVLO_STS),
			  !!(sts0 & SMB_USB_IN_OVLO_STS),
			  smb->off_reason ?: "-");
}
static DEVICE_ATTR_RO(pump_status);

static struct attribute *smb1396_attrs[] = {
	&dev_attr_pump_status.attr,
	NULL
};
ATTRIBUTE_GROUPS(smb1396);

static const struct power_supply_desc smb1396_psy_desc = {
	.name = "smb1396-cp",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = smb1396_props,
	.num_properties = ARRAY_SIZE(smb1396_props),
	.get_property = smb1396_get_prop,
	.set_property = smb1396_set_prop,
	.property_is_writeable = smb1396_writeable,
};

static int smb1396_check_id(struct smb1396 *smb, struct regmap *map,
			    const char *which)
{
	unsigned int rev, type, subtype;
	int ret;

	ret = regmap_read(map, SMB_REVID_REV4, &rev);
	if (!ret)
		ret = regmap_read(map, SMB_REVID_TYPE, &type);
	if (!ret)
		ret = regmap_read(map, SMB_REVID_SUBTYPE, &subtype);
	if (ret)
		return dev_err_probe(smb->dev, ret, "%s pump not answering\n",
				     which);

	dev_info(smb->dev, "%s pump: rev %u, type 0x%02x, subtype 0x%02x\n",
		 which, rev, type, subtype);
	return 0;
}

static void smb1396_unregister_client(void *data)
{
	i2c_unregister_device(data);
}

static void smb1396_off_action(void *data)
{
	struct smb1396 *smb = data;

	cancel_delayed_work_sync(&smb->poll_work);
	scoped_guard(mutex, &smb->lock)
		smb1396_switch_off(smb, "driver removed");
}

static int smb1396_probe(struct i2c_client *client)
{
	struct power_supply_config cfg = {};
	struct device *dev = &client->dev;
	struct i2c_client *sec_client;
	struct smb1396 *smb;
	int ret;

	smb = devm_kzalloc(dev, sizeof(*smb), GFP_KERNEL);
	if (!smb)
		return -ENOMEM;

	smb->dev = dev;
	smb->health = POWER_SUPPLY_HEALTH_GOOD;
	smb->off_reason = "never enabled";
	ret = devm_mutex_init(dev, &smb->lock);
	if (ret)
		return ret;
	INIT_DELAYED_WORK(&smb->poll_work, smb1396_poll);
	i2c_set_clientdata(client, smb);

	smb->main = devm_regmap_init_i2c(client, &smb1396_regmap_config);
	if (IS_ERR(smb->main))
		return PTR_ERR(smb->main);
	ret = smb1396_check_id(smb, smb->main, "main");
	if (ret)
		return ret;

	/* Optional secondary pump: reg = <main>, <secondary>, reg-names */
	sec_client = i2c_new_ancillary_device(client, "secondary",
					      client->addr + 1);
	if (!IS_ERR(sec_client)) {
		ret = devm_add_action_or_reset(dev, smb1396_unregister_client,
					       sec_client);
		if (ret)
			return ret;
		smb->sec = devm_regmap_init_i2c(sec_client,
						&smb1396_regmap_config);
		if (IS_ERR(smb->sec))
			return PTR_ERR(smb->sec);
		if (smb1396_check_id(smb, smb->sec, "secondary"))
			smb->sec = NULL;
	}

	if (dev->of_node && of_property_present(dev->of_node, "monitored-battery")) {
		smb->battery = devm_power_supply_get_by_reference(dev,
								  "monitored-battery");
		if (IS_ERR(smb->battery))
			return dev_err_probe(dev, PTR_ERR(smb->battery),
					     "no battery\n");
		if (!smb->battery)
			return -EPROBE_DEFER;
	}

	ret = devm_add_action_or_reset(dev, smb1396_off_action, smb);
	if (ret)
		return ret;

	cfg.drv_data = smb;
	cfg.fwnode = dev_fwnode(dev);
	cfg.attr_grp = smb1396_groups;
	smb->psy = devm_power_supply_register(dev, &smb1396_psy_desc, &cfg);
	if (IS_ERR(smb->psy))
		return PTR_ERR(smb->psy);

	return 0;
}

static void smb1396_shutdown(struct i2c_client *client)
{
	smb1396_off_action(i2c_get_clientdata(client));
}

static int smb1396_suspend(struct device *dev)
{
	smb1396_off_action(dev_get_drvdata(dev));

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(smb1396_pm, smb1396_suspend, NULL);

static const struct of_device_id smb1396_of_match[] = {
	{ .compatible = "qcom,smb1396-cp" },
	{ }
};
MODULE_DEVICE_TABLE(of, smb1396_of_match);

static const struct i2c_device_id smb1396_id[] = {
	{ "smb1396-cp" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, smb1396_id);

static struct i2c_driver smb1396_driver = {
	.driver = {
		.name = "qcom-smb1396-cp",
		.of_match_table = smb1396_of_match,
		.pm = pm_sleep_ptr(&smb1396_pm),
	},
	.probe = smb1396_probe,
	.shutdown = smb1396_shutdown,
	.id_table = smb1396_id,
};
module_i2c_driver(smb1396_driver);

MODULE_DESCRIPTION("Qualcomm SMB1396 divide-by-2 charge pump");
MODULE_LICENSE("GPL");
