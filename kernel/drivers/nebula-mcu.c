// SPDX-License-Identifier: GPL-2.0
/*
 * Anker Nebula Capsule II (D2421) light-engine MCU ("MV56").
 *
 * The MCU behind AO UART B owns the battery and charger, the top touch keys,
 * the focus motor, keystone (with its own G-sensor), the DLP light engine and
 * the HDMI input switch.  Protocol: docs/mcu-protocol.md in the port's
 * repository.  Frames are
 *
 *	AA | escape( CK SER[4] TYPE CMD[2] [STATUS] PARAMS... ) | AA
 *
 * with CK the byte sum of everything after it except STATUS, AA -> A9 01 and
 * A9 -> A9 00.  The SoC sends requests (type 0x85, answered with 0x05); the
 * MCU sends events (0x86) and repeats each one until the SoC answers with a
 * type 0x06 frame, so this driver must stay bound for the UART to be quiet.
 *
 * Exposes:
 *  - power supplies "nebula-battery" and "nebula-ac"
 *  - an input device for the touch keys and the MCU's sleep request
 *  - sysfs attributes on the serdev device for the projector controls
 *  - a power-off handler that tells the MCU to cut power (otherwise the
 *    board restarts after a PSCI SYSTEM_OFF)
 */

#include <linux/completion.h>
#include <linux/arm-smccc.h>
#include <linux/delay.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/pm.h>
#include <linux/pm_wakeirq.h>
#include <linux/pm_wakeup.h>
#include <linux/power_supply.h>
#include <linux/reboot.h>
#include <linux/serdev.h>
#include <linux/spinlock.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#define SOF			0xaa
#define ESC			0xa9

#define T_SOC_REQ		0x85
#define T_MCU_RSP		0x05
#define T_MCU_REQ		0x86
#define T_SOC_RSP		0x06

/* SoC -> MCU */
#define CMD_SET_KEYSTONE	0x5003
#define CMD_GET_KEYSTONE	0x5004
#define CMD_SET_LOCATION	0x5009
#define CMD_GET_LOCATION	0x500a
#define CMD_SET_COLOR_TEMP	0x500b
#define CMD_GET_COLOR_TEMP	0x500c
#define CMD_SET_HDMI		0x500f
#define CMD_SET_VOLUME		0x5010
#define CMD_GET_VOLUME		0x5011
#define CMD_SET_AUTO_KEYSTONE	0x5016
#define CMD_SET_IMAGE_MODE	0x5018
#define CMD_GET_IMAGE_MODE	0x5019
#define CMD_SET_AUTOFOCUS	0x501a
#define CMD_MANUAL_FOCUS_UI	0x501b
#define CMD_GET_CHARGER		0x501d
#define CMD_POWER_OFF		0x501f
#define CMD_GET_BAT_INFO	0x5020
#define CMD_GET_AUTO_KEYSTONE	0x5021
#define CMD_GET_AUTOFOCUS	0x5022
#define CMD_STANDBY		0x5023
#define CMD_BOOTED		0x5025
#define CMD_LIGHT		0x5026
#define CMD_FOCUS_INC		0x5027	/* raises GET_CURR_STEPS */
#define CMD_FOCUS_DEC		0x5028
#define CMD_GET_FOCUS		0x5029
#define CMD_SET_THERMAL_FOCUS	0x502a
#define CMD_GET_THERMAL_FOCUS	0x502b
#define CMD_GET_VERSION		0x5001

/* MCU -> SoC */
#define MEV_POWER		0x5030	/* [0 sleep, 1 power off, 2 reboot] */
#define MEV_FACTORY		0x5031
#define MEV_KEYSTONE		0x5032
#define MEV_HEARTBEAT		0x5033
#define MEV_CHARGER		0x5034
#define MEV_UPGRADED		0x5035
#define MEV_KEY			0x5036	/* [action 1 down / 0 up, index 1..9] */
#define MEV_HEADSET		0x5038

#define RX_MAX			200	/* stock receive buffer */
#define PARAM_MAX		64
#define REQ_TRIES		3
#define REQ_TIMEOUT_MS		500
#define POLL_INTERVAL		(60 * HZ)

static bool trace;
module_param(trace, bool, 0644);
MODULE_PARM_DESC(trace, "Log every frame received from the MCU");

/*
 * Waking the system: the UART's interrupt keeps running through
 * suspend-to-idle (the "wakeup-source" property on uart_AO_B), and touch
 * keys and power requests wake the system (if power/wakeup of this device is
 * enabled, the default). The heartbeat, every ~30 s, doesn't, unless this
 * is set: a way to test suspend and resume, or measure a long suspend, with
 * nobody at the projector. N wakes on every Nth heartbeat since suspending.
 */
static unsigned int wake_heartbeats;
module_param(wake_heartbeats, uint, 0644);
MODULE_PARM_DESC(wake_heartbeats, "Wake the system on every Nth MCU heartbeat in suspend (testing; 0: never)");
static unsigned int heartbeats;

/*
 * The speaker is driven by the light engine from HDMI audio.  At the MCU's
 * factory gain (100) full-scale audio clips audibly; 75 was still clean.
 */
static int volume = 70;
module_param(volume, int, 0444);
MODULE_PARM_DESC(volume, "Speaker amplifier gain set at probe, 0..100 (-1: leave)");

static const unsigned short nebula_keymap[] = {
	KEY_VOLUMEDOWN, KEY_DOWN, KEY_LEFT, KEY_ENTER,
	KEY_UP, KEY_VOLUMEUP, KEY_RIGHT, KEY_BACK,
};

struct nebula_bat {
	int capacity;		/* % */
	int voltage_mv;
	int adapter;		/* 1 PD, 2 QC, 3 5 V, 255 none */
	int adapter_mv;
	int adapter_ma;
	int charge_ma;
	int discharge_ma;
	int temp_dc;		/* 0.1 degC */
	bool charging;		/* GET_CHARGER / charger event */
	bool valid;
};

struct nebula_mcu {
	struct device *dev;
	struct serdev_device *serdev;

	struct mutex write_lock;	/* one frame on the wire at a time */
	struct mutex req_lock;		/* one request in flight */
	u32 serial;

	/* receive state, only touched from receive_buf */
	u8 rx[RX_MAX];
	size_t rx_len;
	bool rx_overflow;

	/* pending request, protected by lock */
	spinlock_t lock;
	bool waiting;
	u32 want_serial;
	u16 want_cmd;
	int rsp_status;
	u8 rsp[PARAM_MAX];
	int rsp_len;
	struct completion done;

	struct input_dev *input;
	struct power_supply *bat_psy;
	struct power_supply *ac_psy;
	struct nebula_bat bat;
	struct mutex bat_lock;
	struct delayed_work poll_work;
	struct work_struct charger_work;

	int keystone;			/* last value seen, for sysfs */
	char version[32];
};

static size_t nebula_escape(const u8 *in, size_t n, u8 *out)
{
	size_t i, o = 0;

	for (i = 0; i < n; i++) {
		if (in[i] == SOF) {
			out[o++] = ESC;
			out[o++] = 0x01;
		} else if (in[i] == ESC) {
			out[o++] = ESC;
			out[o++] = 0x00;
		} else {
			out[o++] = in[i];
		}
	}
	return o;
}

static int nebula_send(struct nebula_mcu *mcu, u32 serial, u8 type, u16 cmd,
		       const u8 *params, size_t plen, bool ok)
{
	u8 body[10 + PARAM_MAX], wire[2 + 2 * sizeof(body)];
	size_t n = 0, i, w;
	u8 ck = 0;
	int ret;

	if (plen > PARAM_MAX)
		return -EINVAL;

	body[n++] = 0;			/* CK */
	body[n++] = serial >> 24;
	body[n++] = serial >> 16;
	body[n++] = serial >> 8;
	body[n++] = serial;
	body[n++] = type;
	body[n++] = cmd >> 8;
	body[n++] = cmd;
	for (i = 1; i < n; i++)
		ck += body[i];
	if (type == T_MCU_RSP || type == T_SOC_RSP)
		body[n++] = ok ? 0 : 1;	/* STATUS, not summed */
	for (i = 0; i < plen; i++) {
		body[n++] = params[i];
		ck += params[i];
	}
	body[0] = ck;

	wire[0] = SOF;
	w = 1 + nebula_escape(body, n, wire + 1);
	wire[w++] = SOF;

	mutex_lock(&mcu->write_lock);
	ret = serdev_device_write(mcu->serdev, wire, w, HZ);
	mutex_unlock(&mcu->write_lock);
	return ret < 0 ? ret : 0;
}

/*
 * Send a request and wait for its response.  Returns the number of response
 * parameter bytes copied to @rsp, or a negative error (-EIO if the MCU
 * answered with a failure status).
 */
static int nebula_request(struct nebula_mcu *mcu, u16 cmd, const u8 *params,
			  size_t plen, u8 *rsp, size_t rsp_max)
{
	unsigned long flags;
	int try, ret = -ETIMEDOUT;
	u32 serial;

	mutex_lock(&mcu->req_lock);
	serial = ++mcu->serial;
	if (serial == 1)	/* the MCU uses serial 1 for its own events */
		serial = ++mcu->serial;

	for (try = 0; try < REQ_TRIES; try++) {
		spin_lock_irqsave(&mcu->lock, flags);
		reinit_completion(&mcu->done);
		mcu->waiting = true;
		mcu->want_serial = serial;
		mcu->want_cmd = cmd;
		spin_unlock_irqrestore(&mcu->lock, flags);

		ret = nebula_send(mcu, serial, T_SOC_REQ, cmd, params, plen, true);
		if (ret)
			break;
		if (wait_for_completion_timeout(&mcu->done,
						msecs_to_jiffies(REQ_TIMEOUT_MS))) {
			spin_lock_irqsave(&mcu->lock, flags);
			if (mcu->rsp_status) {
				ret = -EIO;
			} else {
				ret = min_t(int, mcu->rsp_len, rsp_max);
				if (rsp && ret)
					memcpy(rsp, mcu->rsp, ret);
			}
			spin_unlock_irqrestore(&mcu->lock, flags);
			break;
		}
		ret = -ETIMEDOUT;
	}

	spin_lock_irqsave(&mcu->lock, flags);
	mcu->waiting = false;
	spin_unlock_irqrestore(&mcu->lock, flags);
	mutex_unlock(&mcu->req_lock);

	if (ret < 0)
		dev_dbg(mcu->dev, "request %04x failed: %d\n", cmd, ret);
	return ret;
}

static int nebula_get_u8(struct nebula_mcu *mcu, u16 cmd)
{
	u8 v;
	int ret = nebula_request(mcu, cmd, NULL, 0, &v, 1);

	if (ret < 0)
		return ret;
	return ret == 1 ? v : -EPROTO;
}

static int nebula_set_u8(struct nebula_mcu *mcu, u16 cmd, u8 v)
{
	int ret = nebula_request(mcu, cmd, &v, 1, NULL, 0);

	return ret < 0 ? ret : 0;
}

/* ---- battery ---------------------------------------------------------- */

static int nebula_bat_update(struct nebula_mcu *mcu)
{
	struct nebula_bat b = { 0 };
	u8 p[14];
	int ret;

	ret = nebula_request(mcu, CMD_GET_BAT_INFO, NULL, 0, p, sizeof(p));
	if (ret < 0)
		return ret;
	if (ret != sizeof(p))
		return -EPROTO;

	b.capacity = p[0];
	b.voltage_mv = get_unaligned_be16(&p[1]);
	b.adapter = p[3];
	b.adapter_mv = get_unaligned_be16(&p[4]);
	b.adapter_ma = get_unaligned_be16(&p[6]);
	b.charge_ma = get_unaligned_be16(&p[8]);
	b.discharge_ma = get_unaligned_be16(&p[10]);
	/* Polarity byte: 0 seen at room temperature; assume nonzero = below 0. */
	b.temp_dc = (p[12] ? -1 : 1) * p[13] * 10;

	ret = nebula_get_u8(mcu, CMD_GET_CHARGER);
	b.charging = ret == 1;
	b.valid = true;

	mutex_lock(&mcu->bat_lock);
	mcu->bat = b;
	mutex_unlock(&mcu->bat_lock);

	power_supply_changed(mcu->bat_psy);
	power_supply_changed(mcu->ac_psy);
	return 0;
}

static void nebula_poll_work(struct work_struct *work)
{
	struct nebula_mcu *mcu = container_of(to_delayed_work(work),
					      struct nebula_mcu, poll_work);

	nebula_bat_update(mcu);
	schedule_delayed_work(&mcu->poll_work, POLL_INTERVAL);
}

static void nebula_charger_work(struct work_struct *work)
{
	struct nebula_mcu *mcu = container_of(work, struct nebula_mcu,
					      charger_work);

	nebula_bat_update(mcu);
}

static enum power_supply_property nebula_bat_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_SCOPE,
};

static int nebula_bat_get(struct power_supply *psy,
			  enum power_supply_property psp,
			  union power_supply_propval *val)
{
	struct nebula_mcu *mcu = power_supply_get_drvdata(psy);
	struct nebula_bat b;

	mutex_lock(&mcu->bat_lock);
	b = mcu->bat;
	mutex_unlock(&mcu->bat_lock);

	if (!b.valid && psp != POWER_SUPPLY_PROP_PRESENT &&
	    psp != POWER_SUPPLY_PROP_TECHNOLOGY && psp != POWER_SUPPLY_PROP_SCOPE)
		return -ENODATA;

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		if (b.charge_ma > 0 || (b.charging && b.capacity < 100))
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
		else if (b.adapter != 255 && b.capacity >= 100)
			val->intval = POWER_SUPPLY_STATUS_FULL;
		else if (b.adapter != 255)
			val->intval = POWER_SUPPLY_STATUS_NOT_CHARGING;
		else
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
		break;
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = 1;
		break;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LION;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		val->intval = b.capacity;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = b.voltage_mv * 1000;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		/* positive while charging */
		val->intval = (b.charge_ma - b.discharge_ma) * 1000;
		break;
	case POWER_SUPPLY_PROP_TEMP:
		val->intval = b.temp_dc;
		break;
	case POWER_SUPPLY_PROP_SCOPE:
		val->intval = POWER_SUPPLY_SCOPE_SYSTEM;
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static enum power_supply_property nebula_ac_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_MAX,
};

static int nebula_ac_get(struct power_supply *psy,
			 enum power_supply_property psp,
			 union power_supply_propval *val)
{
	struct nebula_mcu *mcu = power_supply_get_drvdata(psy);
	struct nebula_bat b;

	mutex_lock(&mcu->bat_lock);
	b = mcu->bat;
	mutex_unlock(&mcu->bat_lock);

	if (!b.valid)
		return -ENODATA;

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = b.adapter != 255;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = b.adapter != 255 ? b.adapter_mv * 1000 : 0;
		break;
	case POWER_SUPPLY_PROP_CURRENT_MAX:
		val->intval = b.adapter != 255 ? b.adapter_ma * 1000 : 0;
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static const struct power_supply_desc nebula_bat_desc = {
	.name = "nebula-battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = nebula_bat_props,
	.num_properties = ARRAY_SIZE(nebula_bat_props),
	.get_property = nebula_bat_get,
};

static const struct power_supply_desc nebula_ac_desc = {
	.name = "nebula-ac",
	.type = POWER_SUPPLY_TYPE_MAINS,
	.properties = nebula_ac_props,
	.num_properties = ARRAY_SIZE(nebula_ac_props),
	.get_property = nebula_ac_get,
};

/* ---- events from the MCU ---------------------------------------------- */

static void nebula_event(struct nebula_mcu *mcu, u32 serial, u16 cmd,
			 const u8 *p, size_t n)
{
	/* Always answer, or the MCU repeats the event back to back. */
	nebula_send(mcu, serial, T_SOC_RSP, cmd, NULL, 0, true);

	switch (cmd) {
	case MEV_HEARTBEAT:
		if (wake_heartbeats && ++heartbeats % wake_heartbeats == 0)
			pm_wakeup_hard_event(mcu->dev);
		break;
	case MEV_KEY:
		pm_wakeup_hard_event(mcu->dev);
		if (n >= 2 && p[1] >= 1 && p[1] <= ARRAY_SIZE(nebula_keymap)) {
			input_report_key(mcu->input, nebula_keymap[p[1] - 1], p[0]);
			input_sync(mcu->input);
		}
		break;
	case MEV_CHARGER:
		if (n >= 1) {
			mutex_lock(&mcu->bat_lock);
			mcu->bat.charging = p[0];
			mutex_unlock(&mcu->bat_lock);
		}
		schedule_work(&mcu->charger_work);
		break;
	case MEV_KEYSTONE:
		/* [sign (1 = non-negative), magnitude], as GET_KEYSTONE */
		if (n == 2)
			mcu->keystone = p[0] ? p[1] : -p[1];
		sysfs_notify(&mcu->dev->kobj, NULL, "keystone");
		break;
	case MEV_HEADSET:
		if (n >= 1) {
			input_report_switch(mcu->input, SW_HEADPHONE_INSERT, p[0]);
			input_sync(mcu->input);
		}
		break;
	case MEV_POWER:
		if (n < 1)
			break;
		pm_wakeup_hard_event(mcu->dev);
		dev_info(mcu->dev, "MCU requests %s\n",
			 p[0] == 0 ? "sleep" : p[0] == 1 ? "power off" : "reboot");
		if (p[0] == 0) {
			input_report_key(mcu->input, KEY_SLEEP, 1);
			input_sync(mcu->input);
			input_report_key(mcu->input, KEY_SLEEP, 0);
			input_sync(mcu->input);
		} else if (p[0] == 1) {
			orderly_poweroff(true);
		} else if (p[0] == 2) {
			orderly_reboot();
		}
		break;
	case MEV_UPGRADED:
		dev_info(mcu->dev, "MCU firmware upgrade finished\n");
		break;
	case MEV_FACTORY:
		dev_info(mcu->dev, "MCU requests a factory reset (ignored)\n");
		break;
	default:
		dev_dbg(mcu->dev, "event %04x (%zu bytes)\n", cmd, n);
	}
}

static void nebula_frame(struct nebula_mcu *mcu, const u8 *wire, size_t wn)
{
	u8 f[RX_MAX];
	size_t i, n = 0, hdr;
	unsigned long flags;
	u8 ck = 0, type;
	u32 serial;
	u16 cmd;

	for (i = 0; i < wn; i++) {
		if (wire[i] == ESC && i + 1 < wn) {
			f[n++] = wire[++i] ? SOF : ESC;
		} else {
			f[n++] = wire[i];
		}
	}
	if (n < 8)
		return;

	type = f[5];
	hdr = (type == T_MCU_RSP || type == T_SOC_RSP) ? 9 : 8;
	if (n < hdr)
		return;
	for (i = 1; i < n; i++)
		if (i != 8 || hdr != 9)
			ck += f[i];
	if (ck != f[0]) {
		dev_dbg(mcu->dev, "bad checksum\n");
		return;
	}

	serial = get_unaligned_be32(&f[1]);
	cmd = get_unaligned_be16(&f[6]);

	if (trace)
		dev_info(mcu->dev, "rx type %02x cmd %04x serial %08x: %*ph\n",
			 type, cmd, serial, (int)(n - hdr), f + hdr);

	if (type == T_MCU_RSP) {
		spin_lock_irqsave(&mcu->lock, flags);
		if (mcu->waiting && serial == mcu->want_serial &&
		    cmd == mcu->want_cmd) {
			mcu->rsp_status = f[8];
			mcu->rsp_len = min_t(int, n - hdr, PARAM_MAX);
			memcpy(mcu->rsp, f + hdr, mcu->rsp_len);
			mcu->waiting = false;
			complete(&mcu->done);
		}
		spin_unlock_irqrestore(&mcu->lock, flags);
	} else if (type == T_MCU_REQ) {
		nebula_event(mcu, serial, cmd, f + hdr, n - hdr);
	}
}

static size_t nebula_receive(struct serdev_device *serdev, const u8 *data,
			     size_t count)
{
	struct nebula_mcu *mcu = serdev_device_get_drvdata(serdev);
	size_t i;

	for (i = 0; i < count; i++) {
		if (data[i] == SOF) {
			if (mcu->rx_len && !mcu->rx_overflow)
				nebula_frame(mcu, mcu->rx, mcu->rx_len);
			mcu->rx_len = 0;
			mcu->rx_overflow = false;
		} else if (mcu->rx_len < RX_MAX) {
			mcu->rx[mcu->rx_len++] = data[i];
		} else {
			mcu->rx_overflow = true;
		}
	}
	return count;
}

static const struct serdev_device_ops nebula_serdev_ops = {
	.receive_buf = nebula_receive,
	.write_wakeup = serdev_device_write_wakeup,
};

/* ---- sysfs ------------------------------------------------------------ */

static ssize_t version_show(struct device *dev, struct device_attribute *a,
			    char *buf)
{
	struct nebula_mcu *mcu = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", mcu->version);
}
static DEVICE_ATTR_RO(version);

/* Simple byte-valued GET/SET pairs. */
struct nebula_attr {
	struct device_attribute attr;
	u16 get, set;
	int min, max;
};

static ssize_t nebula_u8_show(struct device *dev, struct device_attribute *a,
			      char *buf)
{
	struct nebula_attr *na = container_of(a, struct nebula_attr, attr);
	int v = nebula_get_u8(dev_get_drvdata(dev), na->get);

	return v < 0 ? v : sysfs_emit(buf, "%d\n", v);
}

static ssize_t nebula_u8_store(struct device *dev, struct device_attribute *a,
			       const char *buf, size_t len)
{
	struct nebula_attr *na = container_of(a, struct nebula_attr, attr);
	int v, ret;

	ret = kstrtoint(buf, 0, &v);
	if (ret)
		return ret;
	if (v < na->min || v > na->max)
		return -ERANGE;
	ret = nebula_set_u8(dev_get_drvdata(dev), na->set, v);
	return ret ? ret : len;
}

#define NEBULA_ATTR(_name, _get, _set, _min, _max)			\
	static struct nebula_attr nebula_attr_##_name = {		\
		.attr = __ATTR(_name, 0644, nebula_u8_show, nebula_u8_store), \
		.get = _get, .set = _set, .min = _min, .max = _max,	\
	}

/* 1 front, 2 rear, 3 ceiling front, 4 ceiling rear */
NEBULA_ATTR(projection, CMD_GET_LOCATION, CMD_SET_LOCATION, 1, 4);
/* 1 normal, 2 cool, 3 warm */
NEBULA_ATTR(color_temp, CMD_GET_COLOR_TEMP, CMD_SET_COLOR_TEMP, 1, 3);
/* 0 auto, 1 standard, 2 battery saver */
NEBULA_ATTR(image_mode, CMD_GET_IMAGE_MODE, CMD_SET_IMAGE_MODE, 0, 2);
NEBULA_ATTR(auto_keystone, CMD_GET_AUTO_KEYSTONE, CMD_SET_AUTO_KEYSTONE, 0, 1);
NEBULA_ATTR(autofocus, CMD_GET_AUTOFOCUS, CMD_SET_AUTOFOCUS, 0, 1);
NEBULA_ATTR(thermal_focus, CMD_GET_THERMAL_FOCUS, CMD_SET_THERMAL_FOCUS, 0, 1);
/* Light-engine speaker amplifier gain, 0..100 (audio reaches it over HDMI) */
NEBULA_ATTR(volume, CMD_GET_VOLUME, CMD_SET_VOLUME, 0, 100);

static ssize_t keystone_show(struct device *dev, struct device_attribute *a,
			     char *buf)
{
	struct nebula_mcu *mcu = dev_get_drvdata(dev);
	u8 p[2];
	int ret = nebula_request(mcu, CMD_GET_KEYSTONE, NULL, 0, p, 2);

	if (ret < 0)
		return ret;
	if (ret != 2)
		return -EPROTO;
	mcu->keystone = p[0] ? p[1] : -p[1];
	return sysfs_emit(buf, "%d\n", mcu->keystone);
}

static ssize_t keystone_store(struct device *dev, struct device_attribute *a,
			      const char *buf, size_t len)
{
	struct nebula_mcu *mcu = dev_get_drvdata(dev);
	u8 p[2];
	int v, ret;

	ret = kstrtoint(buf, 0, &v);
	if (ret)
		return ret;
	if (v < -40 || v > 40)
		return -ERANGE;
	p[0] = v >= 0;
	p[1] = abs(v);
	ret = nebula_request(mcu, CMD_SET_KEYSTONE, p, 2, NULL, 0);
	if (ret < 0)
		return ret;
	mcu->keystone = v;
	return len;
}
static DEVICE_ATTR_RW(keystone);

static ssize_t focus_position_show(struct device *dev,
				   struct device_attribute *a, char *buf)
{
	int v = nebula_get_u8(dev_get_drvdata(dev), CMD_GET_FOCUS);

	return v < 0 ? v : sysfs_emit(buf, "%d\n", v);
}
static DEVICE_ATTR_RO(focus_position);

/* Write a signed step count: positive raises focus_position. */
static ssize_t focus_step_store(struct device *dev, struct device_attribute *a,
				const char *buf, size_t len)
{
	struct nebula_mcu *mcu = dev_get_drvdata(dev);
	int v, ret;

	ret = kstrtoint(buf, 0, &v);
	if (ret)
		return ret;
	if (!v || abs(v) > 255)
		return -ERANGE;
	ret = nebula_set_u8(mcu, v > 0 ? CMD_FOCUS_INC : CMD_FOCUS_DEC, abs(v));
	return ret ? ret : len;
}
static DEVICE_ATTR_WO(focus_step);

static ssize_t light_store(struct device *dev, struct device_attribute *a,
			   const char *buf, size_t len)
{
	bool on;
	int ret = kstrtobool(buf, &on);

	if (ret)
		return ret;
	ret = nebula_set_u8(dev_get_drvdata(dev), CMD_LIGHT, on);
	return ret ? ret : len;
}
static DEVICE_ATTR_WO(light);

/*
 * Write 1 to switch the light engine to the HDMI input.  The SoC's HDMI link
 * to it drops at once (HPD low) and the MCU never answers the request.  It
 * stays there across SoC reboots, light off/on and CMD_BOOTED; only a power
 * cycle brings the SoC's picture back (docs/mcu-protocol.md, 0x500F).
 */
static ssize_t hdmi_input_store(struct device *dev, struct device_attribute *a,
				const char *buf, size_t len)
{
	bool on;
	int ret = kstrtobool(buf, &on);

	if (ret)
		return ret;
	if (!on)
		return -EINVAL;	/* there is no command to switch back */
	ret = nebula_request(dev_get_drvdata(dev), CMD_SET_HDMI, NULL, 0, NULL, 0);
	if (ret == -ETIMEDOUT)	/* no reply: the switch happens anyway */
		ret = 0;
	return ret < 0 ? ret : len;
}
static DEVICE_ATTR_WO(hdmi_input);

/* Write 1 to make the MCU show its own manual-focus screen. */
static ssize_t manual_focus_ui_store(struct device *dev,
				     struct device_attribute *a,
				     const char *buf, size_t len)
{
	int ret = nebula_request(dev_get_drvdata(dev), CMD_MANUAL_FOCUS_UI,
				 NULL, 0, NULL, 0);

	return ret < 0 ? ret : len;
}
static DEVICE_ATTR_WO(manual_focus_ui);

/* ---- reboot reason ---------------------------------------------------- */

/*
 * Reboot reasons for the vendor U-Boot.  Amlogic's BL31 takes the reason as
 * the first argument of PSCI SYSTEM_RESET and keeps it in AO_SEC_SD_CFG15
 * (writable only from the secure world), where the vendor U-Boot's
 * get_rebootmode finds it.  "update" lands in USB burning mode (1b8e:c003):
 * the way back to tools/tether-boot.sh, and to restoring the stock firmware
 * once Android is gone.
 *
 * The reason comes from reboot(2)'s command ("reboot update" with systemd)
 * or, because busybox/OpenRC reboot drops the argument, from the reboot_mode
 * attribute: echo update > reboot_mode; reboot.
 */
#define PSCI_SYSTEM_RESET	0x84000009

static const struct {
	const char *cmd;
	unsigned long reason;
} nebula_reboot_modes[] = {
	{ "normal",   0 },	/* plain PSCI reset */
	{ "update",   3 },	/* USB burning mode */
	{ "recovery", 2 },
};
static int nebula_reboot_mode;	/* index into nebula_reboot_modes */

static int nebula_reboot_mode_find(const char *cmd)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(nebula_reboot_modes); i++)
		if (sysfs_streq(cmd, nebula_reboot_modes[i].cmd))
			return i;
	return -EINVAL;
}

static ssize_t reboot_mode_show(struct device *dev, struct device_attribute *a,
				char *buf)
{
	return sysfs_emit(buf, "%s\n", nebula_reboot_modes[nebula_reboot_mode].cmd);
}

static ssize_t reboot_mode_store(struct device *dev, struct device_attribute *a,
				 const char *buf, size_t len)
{
	int i = nebula_reboot_mode_find(buf);

	if (i < 0)
		return i;
	nebula_reboot_mode = i;
	return len;
}
static DEVICE_ATTR_RW(reboot_mode);

static int nebula_restart(struct sys_off_data *data)
{
	struct arm_smccc_res res;
	int i = data->cmd ? nebula_reboot_mode_find(data->cmd) : -EINVAL;

	if (i < 0)
		i = nebula_reboot_mode;
	if (nebula_reboot_modes[i].reason)
		arm_smccc_smc(PSCI_SYSTEM_RESET, nebula_reboot_modes[i].reason,
			      0, 0, 0, 0, 0, 0, &res);
	return NOTIFY_DONE;	/* PSCI's handler resets */
}

static struct attribute *nebula_attrs[] = {
	&dev_attr_reboot_mode.attr,
	&dev_attr_version.attr,
	&dev_attr_keystone.attr,
	&dev_attr_focus_position.attr,
	&dev_attr_focus_step.attr,
	&dev_attr_light.attr,
	&dev_attr_hdmi_input.attr,
	&dev_attr_manual_focus_ui.attr,
	&nebula_attr_projection.attr.attr,
	&nebula_attr_color_temp.attr.attr,
	&nebula_attr_image_mode.attr.attr,
	&nebula_attr_auto_keystone.attr.attr,
	&nebula_attr_autofocus.attr.attr,
	&nebula_attr_thermal_focus.attr.attr,
	&nebula_attr_volume.attr.attr,
	NULL,
};
ATTRIBUTE_GROUPS(nebula);

/* ---- power off -------------------------------------------------------- */

static int nebula_power_off_prepare(struct sys_off_data *data)
{
	struct nebula_mcu *mcu = data->cb_data;

	/* Light off, then ask the MCU to cut power once the SoC halts. */
	nebula_set_u8(mcu, CMD_LIGHT, 0);
	if (nebula_request(mcu, CMD_POWER_OFF, NULL, 0, NULL, 0) < 0)
		dev_warn(mcu->dev, "MCU did not acknowledge power off\n");
	return NOTIFY_DONE;
}

/*
 * The MCU's standby line (GPIOAO_6, the "power" key: low while the light
 * engine is dark) through the GPIO interrupt controller, on the edge where
 * the picture comes back: wakes the system when the side button or the
 * remote ends standby. Optional ("standby" in interrupt-names).
 */
static irqreturn_t nebula_standby_irq(int irq, void *data)
{
	struct nebula_mcu *mcu = data;

	pm_wakeup_hard_event(mcu->dev);
	return IRQ_HANDLED;
}

/* ---- probe ------------------------------------------------------------ */

static int nebula_probe(struct serdev_device *serdev)
{
	struct device *dev = &serdev->dev;
	struct power_supply_config psy_cfg = {};
	struct nebula_mcu *mcu;
	int ret, i, irq;

	mcu = devm_kzalloc(dev, sizeof(*mcu), GFP_KERNEL);
	if (!mcu)
		return -ENOMEM;
	mcu->dev = dev;
	mcu->serdev = serdev;
	mutex_init(&mcu->write_lock);
	mutex_init(&mcu->req_lock);
	mutex_init(&mcu->bat_lock);
	spin_lock_init(&mcu->lock);
	init_completion(&mcu->done);
	INIT_DELAYED_WORK(&mcu->poll_work, nebula_poll_work);
	INIT_WORK(&mcu->charger_work, nebula_charger_work);
	serdev_device_set_drvdata(serdev, mcu);

	mcu->input = devm_input_allocate_device(dev);
	if (!mcu->input)
		return -ENOMEM;
	mcu->input->name = "Nebula touch keys";
	mcu->input->phys = "nebula-mcu/input0";
	mcu->input->id.bustype = BUS_RS232;
	for (i = 0; i < ARRAY_SIZE(nebula_keymap); i++)
		input_set_capability(mcu->input, EV_KEY, nebula_keymap[i]);
	input_set_capability(mcu->input, EV_KEY, KEY_SLEEP);
	input_set_capability(mcu->input, EV_SW, SW_HEADPHONE_INSERT);
	ret = input_register_device(mcu->input);
	if (ret)
		return ret;

	serdev_device_set_client_ops(serdev, &nebula_serdev_ops);
	ret = devm_serdev_device_open(dev, serdev);
	if (ret)
		return ret;
	serdev_device_set_baudrate(serdev, 115200);
	serdev_device_set_flow_control(serdev, false);
	ret = serdev_device_set_parity(serdev, SERDEV_PARITY_NONE);
	if (ret)
		return ret;

	psy_cfg.drv_data = mcu;
	mcu->bat_psy = devm_power_supply_register(dev, &nebula_bat_desc, &psy_cfg);
	if (IS_ERR(mcu->bat_psy))
		return PTR_ERR(mcu->bat_psy);
	mcu->ac_psy = devm_power_supply_register(dev, &nebula_ac_desc, &psy_cfg);
	if (IS_ERR(mcu->ac_psy))
		return PTR_ERR(mcu->ac_psy);

	ret = nebula_request(mcu, CMD_GET_VERSION, NULL, 0, (u8 *)mcu->version,
			     sizeof(mcu->version) - 1);
	if (ret < 0)
		return dev_err_probe(dev, ret, "MCU does not answer\n");
	dev_info(dev, "light-engine MCU firmware %s\n", mcu->version);

	/* What stock Android sends once booted: "booted", then light on. */
	nebula_request(mcu, CMD_BOOTED, NULL, 0, NULL, 0);
	nebula_set_u8(mcu, CMD_LIGHT, 1);
	if (volume >= 0 && volume <= 100)
		nebula_set_u8(mcu, CMD_SET_VOLUME, volume);

	ret = devm_register_sys_off_handler(dev, SYS_OFF_MODE_POWER_OFF_PREPARE,
					    SYS_OFF_PRIO_DEFAULT,
					    nebula_power_off_prepare, mcu);
	if (ret)
		return ret;
	/* Before PSCI's own reset handler (priority 129). */
	ret = devm_register_sys_off_handler(dev, SYS_OFF_MODE_RESTART,
					    SYS_OFF_PRIO_HIGH, nebula_restart, NULL);
	if (ret)
		return ret;

	ret = devm_device_init_wakeup(dev);
	if (ret)
		return ret;

	irq = of_irq_get_byname(dev->of_node, "standby");
	if (irq == -EPROBE_DEFER)
		return irq;
	if (irq > 0) {
		ret = devm_request_irq(dev, irq, nebula_standby_irq, 0,
				       "nebula-standby", mcu);
		if (ret)
			return dev_err_probe(dev, ret, "standby interrupt\n");
		ret = devm_pm_set_wake_irq(dev, irq);
		if (ret)
			return ret;
	}

	schedule_delayed_work(&mcu->poll_work, 0);
	return 0;
}

/* No battery polling while suspended: its requests wait on timers. */
static int nebula_suspend(struct device *dev)
{
	struct nebula_mcu *mcu = dev_get_drvdata(dev);

	cancel_delayed_work_sync(&mcu->poll_work);
	heartbeats = 0;
	return 0;
}

static int nebula_resume(struct device *dev)
{
	struct nebula_mcu *mcu = dev_get_drvdata(dev);

	schedule_delayed_work(&mcu->poll_work, 0);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(nebula_pm_ops, nebula_suspend, nebula_resume);

static void nebula_remove(struct serdev_device *serdev)
{
	struct nebula_mcu *mcu = serdev_device_get_drvdata(serdev);

	cancel_delayed_work_sync(&mcu->poll_work);
	cancel_work_sync(&mcu->charger_work);
}

static const struct of_device_id nebula_of_match[] = {
	{ .compatible = "anker,nebula-capsule-ii-mcu" },
	{ }
};
MODULE_DEVICE_TABLE(of, nebula_of_match);

static struct serdev_device_driver nebula_driver = {
	.probe = nebula_probe,
	.remove = nebula_remove,
	.driver = {
		.name = "nebula-mcu",
		.of_match_table = nebula_of_match,
		.dev_groups = nebula_groups,
		.pm = pm_sleep_ptr(&nebula_pm_ops),
	},
};
module_serdev_device_driver(nebula_driver);

MODULE_DESCRIPTION("Anker Nebula Capsule II light-engine MCU");
MODULE_LICENSE("GPL");
