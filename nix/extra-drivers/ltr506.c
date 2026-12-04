// SPDX-License-Identifier: GPL-2.0-only
/*
 * Lite-On LTR-506ALS ambient light and proximity sensor as an IIO device:
 * in_illuminance_raw (ALS counts, not lux) and in_proximity_raw (12 bit).
 * Register map and settings from the stock Glass driver (ltr506als.c and
 * board-notle.c); polled, no interrupt.
 */
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/iio/iio.h>
#include <linux/module.h>
#include <linux/mutex.h>

#define LTR506_ALS_CONTR	0x80
#define LTR506_PS_CONTR		0x81
#define LTR506_PS_LED		0x82	/* followed by PS_N_PULSES */
#define LTR506_PS_MEAS_RATE	0x84
#define LTR506_ALS_MEAS_RATE	0x85
#define LTR506_PART_ID		0x86
#define LTR506_ALS_DATA_0	0x88
#define LTR506_PS_DATA_0	0x8b
#define LTR506_ALS_DATA_CH1_0	0x8d
#define LTR506_INTERRUPT_PRST	0xa4

#define LTR506_SW_RESET		BIT(2)
#define LTR506_MODE		BIT(1)	/* ALS_CONTR / PS_CONTR: active */
#define LTR506_ALS_GAIN(g)	((g) << 3)
#define LTR506_PS_GAIN(g)	((g) << 2)

#define LTR506_PART_V1		0x90
#define LTR506_PART_V2		0x91

struct ltr506 {
	struct i2c_client *client;
	struct mutex lock;
	u8 part;
};

static const struct iio_chan_spec ltr506_channels[] = {
	{
		.type = IIO_LIGHT,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
	},
	{
		.type = IIO_PROXIMITY,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
	},
};

static int ltr506_read_als(struct ltr506 *data)
{
	u8 buf[3];
	int ret;

	/*
	 * The first revision's filtered ALS value is unreliable (stock driver:
	 * bogus zeros under incandescent light), so stock read the raw clear
	 * diode there.
	 */
	if (data->part == LTR506_PART_V1) {
		ret = i2c_smbus_read_i2c_block_data(data->client, LTR506_ALS_DATA_CH1_0, 3, buf);
		if (ret < 0)
			return ret;
		return (buf[2] << 12) | (buf[1] << 4) | (buf[0] >> 4);
	}
	ret = i2c_smbus_read_i2c_block_data(data->client, LTR506_ALS_DATA_0, 2, buf);
	if (ret < 0)
		return ret;
	return buf[0] | (buf[1] << 8);
}

static int ltr506_read_ps(struct ltr506 *data)
{
	u8 buf[2];
	int ret;

	ret = i2c_smbus_read_i2c_block_data(data->client, LTR506_PS_DATA_0, 2, buf);
	if (ret < 0)
		return ret;
	return (buf[0] | (buf[1] << 8)) & 0xfff;
}

static int ltr506_read_raw(struct iio_dev *indio_dev, struct iio_chan_spec const *chan,
			   int *val, int *val2, long mask)
{
	struct ltr506 *data = iio_priv(indio_dev);
	int ret;

	if (mask != IIO_CHAN_INFO_RAW)
		return -EINVAL;

	mutex_lock(&data->lock);
	ret = chan->type == IIO_LIGHT ? ltr506_read_als(data) : ltr506_read_ps(data);
	mutex_unlock(&data->lock);
	if (ret < 0)
		return ret;
	*val = ret;
	return IIO_VAL_INT;
}

static const struct iio_info ltr506_info = {
	.read_raw = ltr506_read_raw,
};

static int ltr506_write(struct i2c_client *client, u8 reg, u8 val)
{
	return i2c_smbus_write_byte_data(client, reg, val);
}

static int ltr506_init(struct ltr506 *data)
{
	struct i2c_client *client = data->client;
	int ret;

	ret = ltr506_write(client, LTR506_ALS_CONTR, LTR506_SW_RESET);
	if (ret)
		return ret;
	msleep(600);

	/* Stock board settings: ALS gain 3, rate 2, 16 bit; PS gain 3, rate 1;
	 * LED 3/1/0 (pulse frequency, duty cycle, peak current), 127 pulses. */
	ret = ltr506_write(client, LTR506_INTERRUPT_PRST, 0x00);
	ret = ret ?: ltr506_write(client, LTR506_ALS_MEAS_RATE, 2);
	ret = ret ?: ltr506_write(client, LTR506_PS_MEAS_RATE, 1);
	ret = ret ?: ltr506_write(client, LTR506_PS_LED, (3 << 5) | (1 << 3) | 0);
	ret = ret ?: ltr506_write(client, LTR506_PS_LED + 1, 127);
	/* The first revision needs the proximity side running for the ALS. */
	ret = ret ?: ltr506_write(client, LTR506_PS_CONTR, LTR506_PS_GAIN(3) | LTR506_MODE);
	ret = ret ?: ltr506_write(client, LTR506_ALS_CONTR, LTR506_ALS_GAIN(3) | LTR506_MODE);
	return ret;
}

static void ltr506_power_down(void *client)
{
	ltr506_write(client, LTR506_ALS_CONTR, 0);
	ltr506_write(client, LTR506_PS_CONTR, 0);
}

static int ltr506_probe(struct i2c_client *client)
{
	struct iio_dev *indio_dev;
	struct ltr506 *data;
	int ret;

	indio_dev = devm_iio_device_alloc(&client->dev, sizeof(*data));
	if (!indio_dev)
		return -ENOMEM;
	data = iio_priv(indio_dev);
	data->client = client;
	mutex_init(&data->lock);

	ret = i2c_smbus_read_byte_data(client, LTR506_PART_ID);
	if (ret < 0)
		return dev_err_probe(&client->dev, ret, "cannot read part id\n");
	if (ret != LTR506_PART_V1 && ret != LTR506_PART_V2)
		return dev_err_probe(&client->dev, -ENODEV, "unknown part id 0x%02x\n", ret);
	data->part = ret;

	ret = ltr506_init(data);
	if (ret)
		return dev_err_probe(&client->dev, ret, "setup failed\n");
	ret = devm_add_action_or_reset(&client->dev, ltr506_power_down, client);
	if (ret)
		return ret;

	indio_dev->name = "ltr506";
	indio_dev->info = &ltr506_info;
	indio_dev->channels = ltr506_channels;
	indio_dev->num_channels = ARRAY_SIZE(ltr506_channels);
	indio_dev->modes = INDIO_DIRECT_MODE;

	dev_info(&client->dev, "LTR-506 part id 0x%02x\n", data->part);
	return devm_iio_device_register(&client->dev, indio_dev);
}

static const struct of_device_id ltr506_of_match[] = {
	{ .compatible = "liteon,ltr506" },
	{ }
};
MODULE_DEVICE_TABLE(of, ltr506_of_match);

static const struct i2c_device_id ltr506_id[] = {
	{ "ltr506" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, ltr506_id);

static struct i2c_driver ltr506_driver = {
	.driver = {
		.name = "ltr506",
		.of_match_table = ltr506_of_match,
	},
	.probe = ltr506_probe,
	.id_table = ltr506_id,
};
module_i2c_driver(ltr506_driver);

MODULE_DESCRIPTION("Lite-On LTR-506ALS light and proximity sensor");
MODULE_LICENSE("GPL");
