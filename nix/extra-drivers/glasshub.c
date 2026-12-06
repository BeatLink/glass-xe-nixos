// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Glass sensor hub (glasshub): a small MCU at i2c4 0x35 that drives the
 * eye-facing IR proximity sensor and reports whether the Glass is worn
 * (don/doff) and winks. Reduced from the stock Glass driver (glasshub.c,
 * Google, GPL-2.0+): no firmware update, no raw prox stream.
 *
 * Reports an input device "glasshub" with SW_FRONT_PROXIMITY = 1 while the
 * Glass is worn, and KEY_PROG1 on a wink once winks are enabled. The MCU's
 * own firmware (already on the part) does the detection.
 */
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/mfd/syscon.h>
#include <linux/of.h>
#include <linux/pm_wakeirq.h>
#include <linux/regmap.h>

#define REG_STATUS		0x00	/* read clears the interrupt sources */
#define REG_PART_ID		0x01
#define REG_VERSION		0x02
#define REG_ENABLE_DON_DOFF	0x05
#define REG_DON_DOFF		0x06
#define REG_ENABLE_WINK		0x07
#define REG_PAUSE		0x0f
#define REG16_DOFF_THRESHOLD	0x80
#define REG16_DON_THRESHOLD	0x81
#define REG16_PROX_RAW		0x82
#define REG16_PROX_DATA		0x83	/* FIFO of buffered samples */

#define CMD_APP_VERSION		0xf6
#define CMD_BOOTLOADER_VERSION	0xf7
#define CMD_BOOT		0xfa

#define IRQ_PASSTHRU		BIT(0)
#define IRQ_WINK		BIT(1)
#define IRQ_DON_DOFF		BIT(2)
#define IRQ_DEBUG		BIT(3)
#define STATUS_OVERFLOW		BIT(7)	/* the MCU's prox sample FIFO is full */
#define PROX_DATA_END		0x8000	/* last sample in the FIFO */

#define GLASSHUB_PART_ID	0xbb
#define MIN_APP_VERSION		((1 << 8) | 12)

/*
 * The thresholds stored on the MCU (don 300, doff 256) sit below this
 * sensor's reading with nothing in front of it (~316); worn reads ~600.
 * Stock Android set them from a per-device calibration. Overridable with
 * glasshub-don-threshold / glasshub-doff-threshold in the device tree.
 */
#define DEFAULT_DON_THRESHOLD	480
#define DEFAULT_DOFF_THRESHOLD	400

struct glasshub {
	struct i2c_client *client;
	struct input_dev *input;
	struct mutex lock;
	u16 don_threshold;
	u16 doff_threshold;
	bool wink;
};

static int glasshub_read(struct glasshub *hub, u8 reg, unsigned int *val)
{
	u8 buf[2] = { };
	int len = reg & 0x80 ? 2 : 1;
	int ret, try;

	for (try = 0; try < 3; try++) {
		ret = i2c_smbus_read_i2c_block_data(hub->client, reg, len, buf);
		if (ret == len) {
			*val = buf[0] | (len == 2 ? buf[1] << 8 : 0);
			return 0;
		}
		msleep(10);
	}
	return ret < 0 ? ret : -EIO;
}

static int glasshub_write(struct glasshub *hub, u8 reg, u16 val)
{
	u8 buf[3] = { reg, val & 0xff, val >> 8 };
	int len = reg & 0x80 ? 3 : 2;
	int ret, try;

	for (try = 0; try < 3; try++) {
		ret = i2c_master_send(hub->client, buf, len);
		if (ret == len)
			return 0;
		msleep(10);
	}
	return ret < 0 ? ret : -EIO;
}

static int glasshub_cmd(struct glasshub *hub, u8 cmd, u8 *rx, int rxlen)
{
	int ret;

	ret = i2c_master_send(hub->client, &cmd, 1);
	if (ret != 1)
		return ret < 0 ? ret : -EIO;
	if (!rxlen)
		return 0;
	ret = i2c_master_recv(hub->client, rx, rxlen);
	return ret == rxlen ? 0 : (ret < 0 ? ret : -EIO);
}

static void glasshub_report_don(struct glasshub *hub)
{
	unsigned int don;

	if (glasshub_read(hub, REG_DON_DOFF, &don))
		return;
	input_report_switch(hub->input, SW_FRONT_PROXIMITY, !!don);
	input_sync(hub->input);
}

static irqreturn_t glasshub_irq(int irq, void *data)
{
	struct glasshub *hub = data;
	unsigned int status;

	mutex_lock(&hub->lock);
	if (glasshub_read(hub, REG_STATUS, &status))
		goto out;
	/*
	 * Buffered samples: nothing here uses them, but the MCU keeps raising
	 * its interrupt (seen at ~50-90/s, status 0x80) until the FIFO is read
	 * out, as the stock driver did. Bounded in case it never ends.
	 */
	if (status & (IRQ_PASSTHRU | IRQ_DEBUG | STATUS_OVERFLOW)) {
		unsigned int v, n;

		for (n = 0; n < 256; n++)
			if (glasshub_read(hub, REG16_PROX_DATA, &v) || v == 0xffff || (v & PROX_DATA_END))
				break;
	}
	if (status & IRQ_DON_DOFF)
		glasshub_report_don(hub);
	if (status & IRQ_WINK) {
		input_report_key(hub->input, KEY_PROG1, 1);
		input_sync(hub->input);
		input_report_key(hub->input, KEY_PROG1, 0);
		input_sync(hub->input);
	}
out:
	mutex_unlock(&hub->lock);
	return IRQ_HANDLED;
}

/*
 * The MCU powers up in its bootloader; CMD_BOOT starts the application,
 * and writing register 0 from the application drops back to the bootloader
 * (which NAKs that write, so its result is ignored). The version commands
 * only answer in the bootloader, which a reset from the application takes
 * longer than 50 ms to reach, so they are retried for about a second: a warm
 * reboot or a driver rebind finds the application still running.
 */
static int glasshub_start(struct glasshub *hub)
{
	struct device *dev = &hub->client->dev;
	unsigned int part;
	u8 ver[2], boot;
	int ret, try;

	glasshub_cmd(hub, REG_STATUS, NULL, 0);
	msleep(50);

	for (try = 0; try < 20; try++) {
		ret = glasshub_cmd(hub, CMD_BOOTLOADER_VERSION, &boot, 1);
		ret = ret ?: glasshub_cmd(hub, CMD_APP_VERSION, ver, 2);
		if (!ret)
			break;
		msleep(50);
	}
	if (ret)
		return dev_err_probe(dev, ret, "no answer from the MCU\n");
	if ((ver[0] << 8 | ver[1]) < MIN_APP_VERSION)
		return dev_err_probe(dev, -ENODEV, "MCU firmware %u.%u too old\n", ver[0], ver[1]);

	for (try = 0; try < 5; try++) {
		ret = glasshub_cmd(hub, CMD_BOOT, NULL, 0);
		msleep(100);
		if (!ret)
			break;
	}
	ret = ret ?: glasshub_read(hub, REG_PART_ID, &part);
	if (ret)
		return dev_err_probe(dev, ret, "MCU application did not start\n");
	if (part != GLASSHUB_PART_ID)
		return dev_err_probe(dev, -ENODEV, "unexpected part id 0x%02x\n", part);

	dev_info(dev, "MCU firmware %u.%u, bootloader %u\n", ver[0], ver[1], boot);
	return 0;
}

static int glasshub_configure(struct glasshub *hub)
{
	int ret;

	ret = glasshub_write(hub, REG16_DOFF_THRESHOLD, hub->doff_threshold);
	ret = ret ?: glasshub_write(hub, REG16_DON_THRESHOLD, hub->don_threshold);
	ret = ret ?: glasshub_write(hub, REG_ENABLE_WINK, hub->wink);
	ret = ret ?: glasshub_write(hub, REG_ENABLE_DON_DOFF, 1);
	/* The MCU comes up paused (stock unpauses it from userspace). */
	ret = ret ?: glasshub_write(hub, REG_PAUSE, 0);
	return ret;
}

static ssize_t proximity_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct glasshub *hub = dev_get_drvdata(dev);
	unsigned int val;
	int ret;

	mutex_lock(&hub->lock);
	ret = glasshub_read(hub, REG16_PROX_RAW, &val);
	mutex_unlock(&hub->lock);
	return ret ?: sysfs_emit(buf, "%u\n", val);
}
static DEVICE_ATTR_RO(proximity);

static ssize_t worn_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct glasshub *hub = dev_get_drvdata(dev);
	unsigned int val;
	int ret;

	mutex_lock(&hub->lock);
	ret = glasshub_read(hub, REG_DON_DOFF, &val);
	mutex_unlock(&hub->lock);
	return ret ?: sysfs_emit(buf, "%u\n", !!val);
}
static DEVICE_ATTR_RO(worn);

static ssize_t threshold_store(struct device *dev, const char *buf, size_t count,
			       u8 reg, u16 *field)
{
	struct glasshub *hub = dev_get_drvdata(dev);
	u16 val;
	int ret;

	ret = kstrtou16(buf, 10, &val);
	if (ret)
		return ret;
	mutex_lock(&hub->lock);
	ret = glasshub_write(hub, reg, val);
	if (!ret)
		*field = val;
	mutex_unlock(&hub->lock);
	return ret ?: count;
}

static ssize_t don_threshold_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", ((struct glasshub *)dev_get_drvdata(dev))->don_threshold);
}

static ssize_t don_threshold_store(struct device *dev, struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct glasshub *hub = dev_get_drvdata(dev);

	return threshold_store(dev, buf, count, REG16_DON_THRESHOLD, &hub->don_threshold);
}
static DEVICE_ATTR_RW(don_threshold);

static ssize_t doff_threshold_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", ((struct glasshub *)dev_get_drvdata(dev))->doff_threshold);
}

static ssize_t doff_threshold_store(struct device *dev, struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct glasshub *hub = dev_get_drvdata(dev);

	return threshold_store(dev, buf, count, REG16_DOFF_THRESHOLD, &hub->doff_threshold);
}
static DEVICE_ATTR_RW(doff_threshold);

static ssize_t wink_enable_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", ((struct glasshub *)dev_get_drvdata(dev))->wink);
}

static ssize_t wink_enable_store(struct device *dev, struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct glasshub *hub = dev_get_drvdata(dev);
	bool val;
	int ret;

	ret = kstrtobool(buf, &val);
	if (ret)
		return ret;
	mutex_lock(&hub->lock);
	ret = glasshub_write(hub, REG_ENABLE_WINK, val);
	if (!ret)
		hub->wink = val;
	mutex_unlock(&hub->lock);
	return ret ?: count;
}
static DEVICE_ATTR_RW(wink_enable);

static struct attribute *glasshub_attrs[] = {
	&dev_attr_proximity.attr,
	&dev_attr_worn.attr,
	&dev_attr_don_threshold.attr,
	&dev_attr_doff_threshold.attr,
	&dev_attr_wink_enable.attr,
	NULL
};
ATTRIBUTE_GROUPS(glasshub);

static void glasshub_pause(void *data)
{
	struct glasshub *hub = data;

	glasshub_write(hub, REG_ENABLE_DON_DOFF, 0);
	glasshub_write(hub, REG_PAUSE, 1);
}

/*
 * The MCU's interrupt line lands on sim_clk (gpio_wk1), in the SIM pad bank.
 * Those pads only read their input with the USIM I/O cell powered up
 * (CONTROL_USIMIO.USIM_PWRDNZ) and its bias cell on in 1.8 V mode
 * (CONTROL_PBIASLITE.USIM_PBIASLITE_PWRDNZ, VMODE clear), as the stock board
 * file set them. Left off, the line reads low forever: no MCU interrupt ever
 * arrives, and the GPIO driver's idle edge replay fires a phantom one on every
 * deep-idle exit (~90/s).
 */
#define USIMIO_PWRDNZ		BIT(28)
#define PBIAS_USIM_PWRDNZ	BIT(28)
#define PBIAS_USIM_VMODE	BIT(27)

static int glasshub_update_syscon(struct device *dev, const char *prop,
				  u32 mask, u32 val)
{
	struct regmap *map;
	unsigned int offset;

	map = syscon_regmap_lookup_by_phandle_args(dev->of_node, prop, 1, &offset);
	if (IS_ERR(map))
		return PTR_ERR(map) == -ENOENT ? 0 : PTR_ERR(map);
	return regmap_update_bits(map, offset, mask, val);
}

static int glasshub_pad_bias(struct device *dev)
{
	int ret;

	ret = glasshub_update_syscon(dev, "google,usimio", USIMIO_PWRDNZ, USIMIO_PWRDNZ);
	ret = ret ?: glasshub_update_syscon(dev, "google,usim-pbias",
					    PBIAS_USIM_PWRDNZ | PBIAS_USIM_VMODE,
					    PBIAS_USIM_PWRDNZ);
	if (ret)
		return dev_err_probe(dev, ret, "cannot power the SIM pad cells\n");
	return 0;
}

static int glasshub_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct glasshub *hub;
	u32 val;
	int ret;

	if (!client->irq)
		return dev_err_probe(dev, -EINVAL, "no interrupt\n");

	hub = devm_kzalloc(dev, sizeof(*hub), GFP_KERNEL);
	if (!hub)
		return -ENOMEM;
	hub->client = client;
	mutex_init(&hub->lock);
	hub->don_threshold = DEFAULT_DON_THRESHOLD;
	hub->doff_threshold = DEFAULT_DOFF_THRESHOLD;
	if (!device_property_read_u32(dev, "glasshub-don-threshold", &val))
		hub->don_threshold = val;
	if (!device_property_read_u32(dev, "glasshub-doff-threshold", &val))
		hub->doff_threshold = val;
	i2c_set_clientdata(client, hub);

	ret = glasshub_start(hub);
	if (ret)
		return ret;

	hub->input = devm_input_allocate_device(dev);
	if (!hub->input)
		return -ENOMEM;
	hub->input->name = "glasshub";
	hub->input->phys = "glasshub/input0";
	hub->input->id.bustype = BUS_I2C;
	input_set_capability(hub->input, EV_SW, SW_FRONT_PROXIMITY);
	input_set_capability(hub->input, EV_KEY, KEY_PROG1);
	ret = input_register_device(hub->input);
	if (ret)
		return ret;

	ret = glasshub_configure(hub);
	if (ret)
		return dev_err_probe(dev, ret, "setup failed\n");
	ret = devm_add_action_or_reset(dev, glasshub_pause, hub);
	if (ret)
		return ret;

	ret = glasshub_pad_bias(dev);
	if (ret)
		return ret;

	ret = devm_request_threaded_irq(dev, client->irq, NULL, glasshub_irq,
					IRQF_ONESHOT, "glasshub", hub);
	if (ret)
		return dev_err_probe(dev, ret, "cannot request irq\n");

	/* Putting the Glass on (or a wink) wakes it from suspend. */
	ret = devm_device_init_wakeup(dev);
	ret = ret ?: devm_pm_set_wake_irq(dev, client->irq);
	if (ret)
		return ret;

	/* Initial state, and clear anything pending from before the irq. */
	mutex_lock(&hub->lock);
	glasshub_read(hub, REG_STATUS, &val);
	glasshub_report_don(hub);
	mutex_unlock(&hub->lock);
	return 0;
}

static const struct of_device_id glasshub_of_match[] = {
	{ .compatible = "google,glasshub" },
	{ }
};
MODULE_DEVICE_TABLE(of, glasshub_of_match);

static const struct i2c_device_id glasshub_id[] = {
	{ "glasshub" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, glasshub_id);

static struct i2c_driver glasshub_driver = {
	.driver = {
		.name = "glasshub",
		.of_match_table = glasshub_of_match,
		.dev_groups = glasshub_groups,
	},
	.probe = glasshub_probe,
	.id_table = glasshub_id,
};
module_i2c_driver(glasshub_driver);

MODULE_DESCRIPTION("Glass sensor hub (don/doff and wink)");
MODULE_LICENSE("GPL");
