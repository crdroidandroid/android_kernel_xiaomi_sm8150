// SPDX-License-Identifier: GPL-2.0-only
/*
 * Goodix GTx8 (Normandy: GT9886/GT9889) I2C touchscreen, core reporting only.
 *
 * Based on the Goodix GTx8 touch driver from Xiaomi's raphael kernel
 * (drivers/input/touchscreen/xiaomi/goodix_driver_gt9886):
 *   Copyright (C) 2015 - 2016 Goodix, Inc.
 *   Copyright (C) 2019 XiaoMi, Inc.
 *   Author: Yulong Cai <caiyulong@goodix.com>
 *
 * Only the coordinate protocol is kept: hardware reset, 16-bit register
 * reads, the touch event packet with its checksum and the status
 * handshake. The IC runs the firmware and configuration stored in its own
 * flash; nothing is ever written to its flash.
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/regulator/consumer.h>

#define GTX8_REG_COORDS_DEFAULT		0x824e
#define GTX8_BYTES_PER_COORD		8
#define GTX8_MAX_CONTACTS		10
#define GTX8_TOUCH_EVENT		0x80
#define GTX8_HEAD_LEN			4

struct gtx8_ts {
	struct i2c_client *client;
	struct input_dev *input;
	struct touchscreen_properties prop;
	struct gpio_desc *reset_gpio;
	struct regulator_bulk_data supplies[2];
	u16 coords_reg;
	u32 max_contacts;
	unsigned int read_errors;	/* consecutive failed event reads */
	unsigned long last_reset;	/* jiffies of the last recovery reset */
};

static int gtx8_read(struct gtx8_ts *ts, u16 reg, u8 *buf, u16 len)
{
	u8 addr[2] = { reg >> 8, reg & 0xff };
	struct i2c_msg msgs[2] = {
		{ .addr = ts->client->addr, .flags = 0, .len = 2, .buf = addr },
		{ .addr = ts->client->addr, .flags = I2C_M_RD, .len = len, .buf = buf },
	};
	int ret;

	ret = i2c_transfer(ts->client->adapter, msgs, ARRAY_SIZE(msgs));
	if (ret != ARRAY_SIZE(msgs))
		return ret < 0 ? ret : -EIO;

	return 0;
}

static int gtx8_write_u8(struct gtx8_ts *ts, u16 reg, u8 val)
{
	u8 buf[3] = { reg >> 8, reg & 0xff, val };
	int ret;

	ret = i2c_master_send(ts->client, buf, sizeof(buf));
	if (ret != sizeof(buf))
		return ret < 0 ? ret : -EIO;

	return 0;
}

static u8 gtx8_checksum(const u8 *data, int len)
{
	u8 sum = 0;

	while (len--)
		sum += *data++;

	return sum;
}

static void gtx8_report(struct gtx8_ts *ts, const u8 *buf, int touch_num)
{
	int i;

	for (i = 0; i < touch_num; i++) {
		const u8 *c = &buf[2 + i * GTX8_BYTES_PER_COORD];
		unsigned int x, y;
		int id = c[0];

		/* Pen contacts (id >= 0x80) are not supported */
		if (id >= 0x80)
			continue;
		id &= 0x0f;
		if (id >= ts->max_contacts)
			continue;

		x = c[1] | (c[2] << 8);
		y = c[3] | (c[4] << 8);

		input_mt_slot(ts->input, id);
		input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, true);
		touchscreen_report_pos(ts->input, &ts->prop, x, y, true);
		input_report_abs(ts->input, ABS_MT_TOUCH_MAJOR, c[5]);
		input_report_abs(ts->input, ABS_MT_PRESSURE, c[5]);
	}

	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
}

/* DEBUG: touch bring-up under Android (revert before release) */
static unsigned int gtx8_dbg_irqs, gtx8_dbg_reports, gtx8_dbg_errs;

static void gtx8_reset(struct gtx8_ts *ts);

/*
 * The panel and the touch IC share I/O power and reset timing on raphael, and
 * msm-5.4 re-initialised the IC from a panel notifier on unblank. Without that
 * hook, recover when the IC stops answering: release all contacts so nothing
 * stays pressed, then reset it, at most once every two seconds.
 */
static void gtx8_recover(struct gtx8_ts *ts)
{
	int i;

	if (time_before(jiffies, ts->last_reset + 2 * HZ))
		return;
	ts->last_reset = jiffies;

	for (i = 0; i < ts->max_contacts; i++) {
		input_mt_slot(ts->input, i);
		input_mt_report_slot_inactive(ts->input);
	}
	input_mt_sync_frame(ts->input);
	input_sync(ts->input);

	dev_warn(&ts->client->dev, "no response after %u reads, resetting\n",
		 ts->read_errors);
	gtx8_reset(ts);
	ts->read_errors = 0;
}

static irqreturn_t gtx8_irq(int irq, void *data)
{
	struct gtx8_ts *ts = data;

	if (!(++gtx8_dbg_irqs % 500))
		dev_info(&ts->client->dev, "dbg: %u irqs, %u reports, %u read errors\n",
			 gtx8_dbg_irqs, gtx8_dbg_reports, gtx8_dbg_errs);
	u8 buf[GTX8_HEAD_LEN + GTX8_BYTES_PER_COORD * GTX8_MAX_CONTACTS];
	int touch_num, ret;

	ret = gtx8_read(ts, ts->coords_reg, buf,
			GTX8_HEAD_LEN + GTX8_BYTES_PER_COORD);
	if (ret) {
		if (++ts->read_errors >= 5)
			gtx8_recover(ts);
		gtx8_dbg_errs++;
		dev_err_ratelimited(&ts->client->dev, "dbg: read %d (irq %u)\n",
				    ret, gtx8_dbg_irqs);
		goto out;
	}
	ts->read_errors = 0;

	/* buf[0]: event status, buf[1]: touch count in the low nibble */
	if (!(buf[0] & GTX8_TOUCH_EVENT))
		goto clear;

	touch_num = buf[1] & 0x0f;
	if (touch_num > ts->max_contacts)
		goto clear;

	if (touch_num > 1) {
		ret = gtx8_read(ts,
				ts->coords_reg + GTX8_HEAD_LEN + GTX8_BYTES_PER_COORD,
				&buf[GTX8_HEAD_LEN + GTX8_BYTES_PER_COORD],
				(touch_num - 1) * GTX8_BYTES_PER_COORD);
		if (ret)
			goto clear;
	}

	if (gtx8_checksum(buf, touch_num * GTX8_BYTES_PER_COORD + GTX8_HEAD_LEN)) {
		dev_dbg(&ts->client->dev, "checksum error\n");
		goto clear;
	}

	if (gtx8_dbg_reports++ < 5)
		dev_info(&ts->client->dev, "dbg: touch %d at %u,%u\n", touch_num,
			 buf[3] | (buf[4] << 8), buf[5] | (buf[6] << 8));
	gtx8_report(ts, buf, touch_num);

clear:
	/* Handshake: clear the event status so the IC can post the next one */
	gtx8_write_u8(ts, ts->coords_reg, 0);
out:
	return IRQ_HANDLED;
}

static void gtx8_reset(struct gtx8_ts *ts)
{
	/* Normandy reset: low for 2 ms, then 100 ms for the firmware to start */
	gpiod_set_value_cansleep(ts->reset_gpio, 1);
	usleep_range(2000, 2500);
	gpiod_set_value_cansleep(ts->reset_gpio, 0);
	msleep(100);
}

static void gtx8_power_off(void *data)
{
	struct gtx8_ts *ts = data;

	regulator_bulk_disable(ARRAY_SIZE(ts->supplies), ts->supplies);
}

static int gtx8_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct gtx8_ts *ts;
	u32 reg;
	int ret;

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;

	ts->client = client;
	i2c_set_clientdata(client, ts);

	ts->supplies[0].supply = "vdd";
	ts->supplies[1].supply = "avdd";
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(ts->supplies), ts->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get supplies\n");

	ts->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ts->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ts->reset_gpio),
				     "failed to get reset gpio\n");

	ts->coords_reg = GTX8_REG_COORDS_DEFAULT;
	if (!device_property_read_u32(dev, "goodix,coords-reg", &reg))
		ts->coords_reg = reg;

	ts->max_contacts = GTX8_MAX_CONTACTS;
	device_property_read_u32(dev, "goodix,max-contacts", &ts->max_contacts);
	ts->max_contacts = clamp_t(u32, ts->max_contacts, 1, GTX8_MAX_CONTACTS);

	ret = regulator_bulk_enable(ARRAY_SIZE(ts->supplies), ts->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "failed to enable supplies\n");
	ret = devm_add_action_or_reset(dev, gtx8_power_off, ts);
	if (ret)
		return ret;

	gtx8_reset(ts);

	ts->input = devm_input_allocate_device(dev);
	if (!ts->input)
		return -ENOMEM;

	ts->input->name = "Goodix GTx8 Touchscreen";
	ts->input->id.bustype = BUS_I2C;

	input_set_abs_params(ts->input, ABS_MT_POSITION_X, 0, 1079, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_POSITION_Y, 0, 2339, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_PRESSURE, 0, 255, 0, 0);
	touchscreen_parse_properties(ts->input, true, &ts->prop);

	ret = input_mt_init_slots(ts->input, ts->max_contacts,
				  INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);
	if (ret)
		return ret;

	ret = input_register_device(ts->input);
	if (ret)
		return ret;

	ret = devm_request_threaded_irq(dev, client->irq, NULL, gtx8_irq,
					IRQF_ONESHOT, "goodix-gtx8", ts);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request irq\n");

	dev_info(dev, "dbg: registered, irq %d, coords reg %#x\n", client->irq,
		 ts->coords_reg);
	return 0;
}

static const struct of_device_id gtx8_of_match[] = {
	{ .compatible = "goodix,gt9886" },
	{ .compatible = "goodix,gt9889" },
	{ }
};
MODULE_DEVICE_TABLE(of, gtx8_of_match);

static const struct i2c_device_id gtx8_id[] = {
	{ "gt9886" },
	{ "gt9889" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, gtx8_id);

static struct i2c_driver gtx8_driver = {
	.probe = gtx8_probe,
	.id_table = gtx8_id,
	.driver = {
		.name = "goodix-gtx8",
		.of_match_table = gtx8_of_match,
	},
};
module_i2c_driver(gtx8_driver);

MODULE_DESCRIPTION("Goodix GTx8 (GT9886/GT9889) touchscreen driver");
MODULE_LICENSE("GPL");
