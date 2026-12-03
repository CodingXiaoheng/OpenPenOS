// SPDX-License-Identifier: GPL-2.0
/*
 * Clean-room Sitronix CF1216 I2C Touchscreen Driver for OpenPenOS (Linux 6.1+)
 *
 * Hardware protocol documented from Youdao Dictionary Pen X3S (Cherry-3566_V0):
 *  - I2C7-bit addr: 0x55 on i2c1, powered by vcc_lcd (3.3V)
 *  - Hardware reset (GPIO0_C2): active-low physical pulse (1 -> 10ms -> 0 -> 10ms -> 1 -> 150ms)
 *  - Interrupt (GPIO0_C4): falling-edge triggered (IRQF_TRIGGER_FALLING | IRQF_ONESHOT)
 *  - Register read timing: 1-byte register write, >=50us MCU turnaround delay, then N-byte read
 *  - Touch report @ 0x11: byte 0 = key mask; 4-byte records @ 0x12 + 4*i:
 *      valid = p[0] & 0x80
 *      raw_x = p[1] | ((p[0] & 0x70) << 4)   (+113 visible window X-offset inside 480x800)
 *      raw_y = p[2] | ((p[0] & 0x0f) << 8)
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pm.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>

#define SITRONIX_DRV_NAME		"sitronix_cf1216"

#define STX_REG_FW_VERSION		0x00
#define STX_REG_STATUS			0x01
#define STX_REG_XY_RES_H		0x04
#define STX_REG_FW_REVISION		0x0C
#define STX_REG_KEYS			0x11
#define STX_REG_MAX_TOUCHES		0x3F
#define STX_REG_CHIP_ID			0xF4

#define STX_STATUS_ISP_MODE		0x06
#define STX_MAX_SUPPORTED_TOUCHES	10
#define STX_DEFAULT_MAX_X		480
#define STX_DEFAULT_MAX_Y		800
#define STX_DEFAULT_X_OFFSET		113

static int x_offset = STX_DEFAULT_X_OFFSET;
module_param(x_offset, int, 0644);
MODULE_PARM_DESC(x_offset, "Horizontal coordinate offset into 480x800 panel (default: 113)");

static bool debug_raw;
module_param(debug_raw, bool, 0644);
MODULE_PARM_DESC(debug_raw, "Log touch down coordinates to dmesg for bring-up verification");

struct sitronix_cf1216_ts {
	struct i2c_client *client;
	struct input_dev *input;
	struct regulator *vdd;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *irq_gpio;
	struct touchscreen_properties prop;
	struct mutex io_lock;
	int irq;
	u8 max_touches;
	u32 x_offset;
	bool suspended;
};

static int sitronix_read_bytes(struct sitronix_cf1216_ts *ts, u8 reg, void *buf, size_t len)
{
	int ret;

	mutex_lock(&ts->io_lock);

	ret = i2c_master_send(ts->client, &reg, 1);
	if (ret < 0)
		goto out;
	if (ret != 1) {
		ret = -EIO;
		goto out;
	}

	/* CF1216 MCU requires >=50us turnaround between reg offset and data phase */
	usleep_range(50, 100);

	ret = i2c_master_recv(ts->client, buf, len);
	if (ret < 0)
		goto out;
	if (ret != len) {
		ret = -EIO;
		goto out;
	}

	usleep_range(50, 100);
	ret = 0;

out:
	mutex_unlock(&ts->io_lock);
	return ret;
}

static void sitronix_hw_reset(struct sitronix_cf1216_ts *ts)
{
	if (!ts->reset_gpio)
		return;

	gpiod_set_raw_value_cansleep(ts->reset_gpio, 1);
	msleep(10);
	gpiod_set_raw_value_cansleep(ts->reset_gpio, 0);
	msleep(10);
	gpiod_set_raw_value_cansleep(ts->reset_gpio, 1);
	msleep(150);
}

static void sitronix_release_all_touches(struct sitronix_cf1216_ts *ts)
{
	int i;

	for (i = 0; i < ts->max_touches; i++) {
		input_mt_slot(ts->input, i);
		input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, false);
	}
	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
}

static irqreturn_t sitronix_ts_irq_thread(int irq, void *dev_id)
{
	struct sitronix_cf1216_ts *ts = dev_id;
	u8 buf[1 + 4 * STX_MAX_SUPPORTED_TOUCHES] = { 0 };
	size_t read_len = 4 * ts->max_touches;
	int i, ret;

	if (ts->suspended)
		return IRQ_HANDLED;

	ret = sitronix_read_bytes(ts, STX_REG_KEYS, buf, read_len);
	if (ret) {
		dev_err_ratelimited(&ts->client->dev, "failed to read touch report: %d\n", ret);
		return IRQ_HANDLED;
	}

	for (i = 0; i < ts->max_touches; i++) {
		const u8 *p = &buf[1 + 4 * i];
		bool valid = !!(p[0] & 0x80);

		input_mt_slot(ts->input, i);
		input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, valid);

		if (valid) {
			u16 raw_x = p[1] | ((p[0] & 0x70) << 4);
			u16 raw_y = p[2] | ((p[0] & 0x0f) << 8);
			u16 x = clamp_val((int)raw_x + (int)ts->x_offset, 0, STX_DEFAULT_MAX_X - 1);
			u16 y = clamp_val((int)raw_y, 0, STX_DEFAULT_MAX_Y - 1);

			touchscreen_report_pos(ts->input, &ts->prop, x, y, true);
			if (unlikely(debug_raw))
				dev_info_ratelimited(&ts->client->dev,
						     "slot=%d raw=(%u,%u) mapped=(%u,%u)\n",
						     i, raw_x, raw_y, x, y);
		}
	}

	input_mt_sync_frame(ts->input);
	input_sync(ts->input);

	return IRQ_HANDLED;
}

static void sitronix_regulator_disable_action(void *data)
{
	struct regulator *vdd = data;

	regulator_disable(vdd);
}

static int sitronix_probe_chip(struct sitronix_cf1216_ts *ts)
{
	u8 status[8] = { 0 };
	u8 fw_ver = 0;
	u8 fw_rev[4] = { 0 };
	u8 chip_id[3] = { 0 };
	u8 xy_res[3] = { 0 };
	u8 max_t = 0;
	u8 dev_status, err_code;
	u16 sensor_x, sensor_y;
	int ret;

	ret = sitronix_read_bytes(ts, STX_REG_STATUS, status, sizeof(status));
	if (ret) {
		dev_err(&ts->client->dev, "failed to read status reg 0x01: %d\n", ret);
		return ret;
	}

	dev_status = status[0] & 0x0f;
	err_code = status[0] >> 4;
	if (dev_status == STX_STATUS_ISP_MODE || (err_code == 8 && dev_status == 0)) {
		dev_err(&ts->client->dev,
			"unexpected controller status=0x%02x (dev_status=%u err=%u)\n",
			status[0], dev_status, err_code);
		return -ENODEV;
	}

	sitronix_read_bytes(ts, STX_REG_FW_VERSION, &fw_ver, 1);
	sitronix_read_bytes(ts, STX_REG_FW_REVISION, fw_rev, sizeof(fw_rev));
	sitronix_read_bytes(ts, STX_REG_CHIP_ID, chip_id, sizeof(chip_id));
	sitronix_read_bytes(ts, STX_REG_XY_RES_H, xy_res, sizeof(xy_res));

	ret = sitronix_read_bytes(ts, STX_REG_MAX_TOUCHES, &max_t, 1);
	if (ret || max_t == 0)
		max_t = 2;
	else if (max_t > STX_MAX_SUPPORTED_TOUCHES)
		max_t = STX_MAX_SUPPORTED_TOUCHES;

	ts->max_touches = max_t;
	sensor_x = ((xy_res[0] & 0x70) << 4) | xy_res[1];
	sensor_y = ((xy_res[0] & 0x0f) << 8) | xy_res[2];

	dev_info(&ts->client->dev,
		 "Sitronix CF1216 online: chip_id=%02x:%02x:%02x fw=0x%02x (%u.%u.%u.%u) status=0x%02x sensor=%ux%u max_touches=%u x_offset=%u\n",
		 chip_id[0], chip_id[1], chip_id[2], fw_ver,
		 fw_rev[0], fw_rev[1], fw_rev[2], fw_rev[3],
		 status[0], sensor_x, sensor_y, ts->max_touches, ts->x_offset);

	return 0;
}

static int sitronix_ts_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct sitronix_cf1216_ts *ts;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -ENODEV;

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;

	ts->client = client;
	mutex_init(&ts->io_lock);
	i2c_set_clientdata(client, ts);

	ts->x_offset = x_offset;
	of_property_read_u32(dev->of_node, "youdao,x-offset", &ts->x_offset);

	ts->vdd = devm_regulator_get(dev, "power");
	if (IS_ERR(ts->vdd))
		return dev_err_probe(dev, PTR_ERR(ts->vdd), "failed to get power-supply\n");

	ret = regulator_enable(ts->vdd);
	if (ret)
		return dev_err_probe(dev, ret, "failed to enable power-supply\n");

	ret = devm_add_action_or_reset(dev, sitronix_regulator_disable_action, ts->vdd);
	if (ret)
		return ret;

	msleep(20);

	ts->reset_gpio = devm_gpiod_get_optional(dev, "sitronix,reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ts->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ts->reset_gpio), "failed to get reset GPIO\n");

	ts->irq_gpio = devm_gpiod_get_optional(dev, "sitronix,interrupt", GPIOD_IN);
	if (IS_ERR(ts->irq_gpio))
		return dev_err_probe(dev, PTR_ERR(ts->irq_gpio), "failed to get interrupt GPIO\n");

	ts->irq = client->irq;
	if (ts->irq <= 0 && ts->irq_gpio)
		ts->irq = gpiod_to_irq(ts->irq_gpio);
	if (ts->irq <= 0)
		return dev_err_probe(dev, -EINVAL, "no valid touchscreen IRQ\n");

	sitronix_hw_reset(ts);

	ret = sitronix_probe_chip(ts);
	if (ret)
		return ret;

	ts->input = devm_input_allocate_device(dev);
	if (!ts->input)
		return -ENOMEM;

	ts->input->name = "sitronix-cf1216";
	ts->input->id.bustype = BUS_I2C;
	ts->input->dev.parent = dev;

	input_set_abs_params(ts->input, ABS_MT_POSITION_X, 0, STX_DEFAULT_MAX_X - 1, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_POSITION_Y, 0, STX_DEFAULT_MAX_Y - 1, 0, 0);
	touchscreen_parse_properties(ts->input, true, &ts->prop);

	ret = input_mt_init_slots(ts->input, ts->max_touches,
				  INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);
	if (ret)
		return ret;

	ret = input_register_device(ts->input);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register input device\n");

	ret = devm_request_threaded_irq(dev, ts->irq, NULL, sitronix_ts_irq_thread,
					IRQF_TRIGGER_FALLING | IRQF_ONESHOT,
					SITRONIX_DRV_NAME, ts);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request IRQ %d\n", ts->irq);

	return 0;
}

static int __maybe_unused sitronix_ts_suspend(struct device *dev)
{
	struct sitronix_cf1216_ts *ts = dev_get_drvdata(dev);

	if (ts->suspended)
		return 0;

	ts->suspended = true;
	disable_irq(ts->irq);
	sitronix_release_all_touches(ts);

	if (ts->reset_gpio) {
		gpiod_set_raw_value_cansleep(ts->reset_gpio, 0);
		msleep(10);
	}

	regulator_disable(ts->vdd);
	return 0;
}

static int __maybe_unused sitronix_ts_resume(struct device *dev)
{
	struct sitronix_cf1216_ts *ts = dev_get_drvdata(dev);
	int ret;

	if (!ts->suspended)
		return 0;

	ret = regulator_enable(ts->vdd);
	if (ret) {
		dev_err(dev, "failed to re-enable vdd on resume: %d\n", ret);
		return ret;
	}

	msleep(20);
	sitronix_hw_reset(ts);
	ts->suspended = false;
	enable_irq(ts->irq);

	return 0;
}

static SIMPLE_DEV_PM_OPS(sitronix_ts_pm_ops, sitronix_ts_suspend, sitronix_ts_resume);

static const struct of_device_id sitronix_ts_of_match[] = {
	{ .compatible = "sitronix,cf1216" },
	{ }
};
MODULE_DEVICE_TABLE(of, sitronix_ts_of_match);

static const struct i2c_device_id sitronix_ts_id[] = {
	{ "cf1216", 0 },
	{ "sitronix_cf1216", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, sitronix_ts_id);

static struct i2c_driver sitronix_ts_driver = {
	.driver = {
		.name = SITRONIX_DRV_NAME,
		.of_match_table = sitronix_ts_of_match,
		.pm = &sitronix_ts_pm_ops,
	},
	.probe_new = sitronix_ts_probe,
	.id_table = sitronix_ts_id,
};
module_i2c_driver(sitronix_ts_driver);

MODULE_DESCRIPTION("Sitronix CF1216 I2C Touchscreen Driver for OpenPenOS");
MODULE_LICENSE("GPL");
