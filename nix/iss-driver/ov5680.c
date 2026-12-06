// SPDX-License-Identifier: GPL-2.0
/*
 * OmniVision OV5680 5 MP raw Bayer sensor, as fitted to Google Glass Explorer
 * Edition (XE): 2-lane MIPI CSI-2 into the OMAP4 ISS CSI2A receiver.
 *
 * Modes and init sequence are the ones the stock Glass camera firmware wrote
 * (ov5680-regs.h). Exposure and gain are under manual control (0x3503 = 0x07
 * in the init table), so this driver exposes them as controls; there is no
 * on-sensor ISP use beyond what the tables configure.
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <linux/units.h>
#include <media/v4l2-cci.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-subdev.h>

#include "ov5680-regs.h"

#define OV5680_REG_CHIP_ID		CCI_REG16(0x300a)
#define OV5680_CHIP_ID			0x5680

#define OV5680_REG_SOFT_RESET		CCI_REG8(0x0103)
#define OV5680_REG_MODE_SELECT		CCI_REG8(0x0100)
#define OV5680_MODE_STREAMING		0x01
#define OV5680_MODE_STANDBY		0x00

/* Exposure in lines, 4 fractional bits: 0x3500[3:0] 0x3501 0x3502[7:4]. */
#define OV5680_REG_EXPOSURE		CCI_REG24(0x3500)
#define OV5680_EXPOSURE_MIN		4
#define OV5680_EXPOSURE_MARGIN		8
#define OV5680_EXPOSURE_STEP		1

/* Real gain, 0x350a[1:0] 0x350b, 0x10 = 1x. */
#define OV5680_REG_ANALOGUE_GAIN	CCI_REG16(0x350a)
#define OV5680_GAIN_MIN			0x10
#define OV5680_GAIN_MAX			0xf8
#define OV5680_GAIN_DEFAULT		0x20

#define OV5680_REG_HTS			CCI_REG16(0x380c)
#define OV5680_REG_VTS			CCI_REG16(0x380e)
#define OV5680_VTS_MAX			0x7fff

#define OV5680_NUM_LANES		2
#define OV5680_BITS_PER_PIXEL		10
#define OV5680_MBUS_CODE		MEDIA_BUS_FMT_SBGGR10_1X10

/* Sensor PLL registers the mode tables change. */
#define OV5680_REG_MIPI_PREDIV		0x30b4
#define OV5680_REG_MIPI_MULT		0x30b3
#define OV5680_REG_MIPI_DIV		0x30b6

static const char * const ov5680_supply_names[] = {
	"avdd",		/* 2.8 V analogue (TWL6030 VAUX2) */
	"dovdd",	/* 1.8 V I/O */
	"dvdd",		/* 1.2 V core (TWL6030 VAUX3) */
};

struct ov5680_mode {
	u32 width;
	u32 height;
	u32 hts;
	u32 vts;
	const struct cci_reg_sequence *regs;
	unsigned int num_regs;
	u8 mipi_mult;		/* 0x30b3 in the table */
	u8 mipi_div;		/* 0x30b6 in the table (1 if absent) */
};

#define OV5680_MODE(w, h, hts_, vts_, tbl, mult, div) {			\
	.width = (w), .height = (h), .hts = (hts_), .vts = (vts_),	\
	.regs = (tbl), .num_regs = ARRAY_SIZE(tbl),			\
	.mipi_mult = (mult), .mipi_div = (div) }

/* HTS/VTS and PLL values as in each table. */
static const struct ov5680_mode ov5680_modes[] = {
	OV5680_MODE(2592, 1944, 0x0af8, 0x07d0, ov5680_mode0_regs, 0x82, 1),
	OV5680_MODE(2592, 1458, 0x0b0e, 0x07c0, ov5680_mode3_regs, 0x82, 1),
	OV5680_MODE(1920, 1080, 0x09f0, 0x0460, ov5680_mode4_regs, 0x7d, 1),
	OV5680_MODE(1296,  972, 0x0a80, 0x0414, ov5680_mode2_regs, 0x82, 1),
	OV5680_MODE(1280,  720, 0x0a80, 0x07d8, ov5680_mode5_regs, 0x7d, 1),
	OV5680_MODE( 640,  480, 0x0a20, 0x020a, ov5680_mode7_regs, 0x4b, 2),
};

struct ov5680 {
	struct device *dev;
	struct regmap *regmap;
	struct clk *xclk;
	u32 xclk_rate;
	struct gpio_desc *reset_gpio;
	struct regulator_bulk_data supplies[ARRAY_SIZE(ov5680_supply_names)];
	/*
	 * Optional: the pad bias cell of the bank the reset GPIO lives in. On
	 * the Glass that is the OMAP4 MMC1 bank (gpio_100), which must be
	 * powered at 1.8 V for the line to reach the sensor.
	 */
	struct regulator *gpio_io;

	struct v4l2_subdev sd;
	struct media_pad pad;
	struct v4l2_ctrl_handler ctrls;
	struct v4l2_ctrl *link_freq;
	struct v4l2_ctrl *pixel_rate;
	struct v4l2_ctrl *vblank;
	struct v4l2_ctrl *hblank;
	struct v4l2_ctrl *exposure;

	const struct ov5680_mode *mode;
	s64 link_freqs[ARRAY_SIZE(ov5680_modes)];
};

static inline struct ov5680 *to_ov5680(struct v4l2_subdev *sd)
{
	return container_of(sd, struct ov5680, sd);
}

/*
 * Per-lane bit rate from the MIPI PLL as the tables program it:
 *   xclk / prediv (0x30b4 = 3) * mult (0x30b3) / 2 / div (0x30b6)
 * UNVERIFIED: the OV5680 PLL is undocumented here; this reading gives
 * 2592x1944 at ~15 fps with a 19.2 MHz XCLK. The link frequency (half the
 * bit rate, DDR) feeds the ISS CSI-2 PHY timing.
 */
static s64 ov5680_link_freq(const struct ov5680 *ov, const struct ov5680_mode *m)
{
	u64 rate = (u64)ov->xclk_rate * m->mipi_mult;

	return div_u64(rate, 3 * 2 * m->mipi_div) / 2;
}

static unsigned int ov5680_mode_index(const struct ov5680_mode *m)
{
	return m - ov5680_modes;
}

static s64 ov5680_pixel_rate(s64 link_freq)
{
	/* div_s64: 32-bit ARM has no plain 64-bit division in the kernel. */
	return div_s64(link_freq * 2 * OV5680_NUM_LANES, OV5680_BITS_PER_PIXEL);
}

/* ---------------------------------------------------------------------------
 * Power
 */

static int ov5680_power_on(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct ov5680 *ov = to_ov5680(sd);
	int ret;

	if (ov->gpio_io) {
		ret = regulator_set_voltage(ov->gpio_io, 1800000, 1800000);
		ret = ret ?: regulator_enable(ov->gpio_io);
		if (ret) {
			dev_err(dev, "cannot power the reset GPIO's pad bank: %d\n", ret);
			return ret;
		}
	}

	gpiod_set_value_cansleep(ov->reset_gpio, 1);

	ret = regulator_bulk_enable(ARRAY_SIZE(ov->supplies), ov->supplies);
	if (ret)
		goto err_io;

	ret = clk_prepare_enable(ov->xclk);
	if (ret)
		goto err_supplies;

	usleep_range(1000, 2000);
	gpiod_set_value_cansleep(ov->reset_gpio, 0);
	/* 8192 XCLK cycles before the first SCCB access. */
	usleep_range(8000, 10000);

	return 0;

err_supplies:
	regulator_bulk_disable(ARRAY_SIZE(ov->supplies), ov->supplies);
err_io:
	gpiod_set_value_cansleep(ov->reset_gpio, 1);
	if (ov->gpio_io)
		regulator_disable(ov->gpio_io);
	return ret;
}

static int ov5680_power_off(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct ov5680 *ov = to_ov5680(sd);

	gpiod_set_value_cansleep(ov->reset_gpio, 1);
	clk_disable_unprepare(ov->xclk);
	regulator_bulk_disable(ARRAY_SIZE(ov->supplies), ov->supplies);
	if (ov->gpio_io)
		regulator_disable(ov->gpio_io);

	return 0;
}

/* ---------------------------------------------------------------------------
 * Controls
 */

static int ov5680_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct ov5680 *ov = container_of(ctrl->handler, struct ov5680, ctrls);
	const struct ov5680_mode *m = ov->mode;
	int ret = 0;

	if (ctrl->id == V4L2_CID_VBLANK) {
		s64 max = m->height + ctrl->val - OV5680_EXPOSURE_MARGIN;

		__v4l2_ctrl_modify_range(ov->exposure, OV5680_EXPOSURE_MIN, max,
					 OV5680_EXPOSURE_STEP,
					 min(ov->exposure->val, (s32)max));
	}

	/* Written only while powered; the stream start applies them. */
	if (!pm_runtime_get_if_active(ov->dev))
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_EXPOSURE:
		cci_write(ov->regmap, OV5680_REG_EXPOSURE, (u32)ctrl->val << 4, &ret);
		break;
	case V4L2_CID_ANALOGUE_GAIN:
		cci_write(ov->regmap, OV5680_REG_ANALOGUE_GAIN, ctrl->val, &ret);
		break;
	case V4L2_CID_VBLANK:
		cci_write(ov->regmap, OV5680_REG_VTS, m->height + ctrl->val, &ret);
		break;
	default:
		break;
	}

	pm_runtime_put(ov->dev);
	return ret;
}

static const struct v4l2_ctrl_ops ov5680_ctrl_ops = {
	.s_ctrl = ov5680_set_ctrl,
};

static void ov5680_update_mode_ctrls(struct ov5680 *ov)
{
	const struct ov5680_mode *m = ov->mode;
	unsigned int i = ov5680_mode_index(m);
	s64 vblank = m->vts - m->height;

	__v4l2_ctrl_s_ctrl(ov->link_freq, i);
	__v4l2_ctrl_s_ctrl_int64(ov->pixel_rate,
				 ov5680_pixel_rate(ov->link_freqs[i]));
	__v4l2_ctrl_modify_range(ov->hblank, m->hts - m->width,
				 m->hts - m->width, 1, m->hts - m->width);
	__v4l2_ctrl_modify_range(ov->vblank, vblank,
				 OV5680_VTS_MAX - m->height, 1, vblank);
	__v4l2_ctrl_s_ctrl(ov->vblank, vblank);
}

static int ov5680_init_controls(struct ov5680 *ov)
{
	struct v4l2_ctrl_handler *h = &ov->ctrls;
	const struct ov5680_mode *m = ov->mode;
	struct v4l2_fwnode_device_properties props;
	s64 vblank = m->vts - m->height;
	int ret;

	v4l2_ctrl_handler_init(h, 10);

	ov->link_freq = v4l2_ctrl_new_int_menu(h, &ov5680_ctrl_ops,
					       V4L2_CID_LINK_FREQ,
					       ARRAY_SIZE(ov->link_freqs) - 1,
					       ov5680_mode_index(m),
					       ov->link_freqs);
	if (ov->link_freq)
		ov->link_freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	ov->pixel_rate = v4l2_ctrl_new_std(h, &ov5680_ctrl_ops,
					   V4L2_CID_PIXEL_RATE, 1, INT_MAX, 1,
					   ov5680_pixel_rate(ov->link_freqs[ov5680_mode_index(m)]));
	ov->hblank = v4l2_ctrl_new_std(h, &ov5680_ctrl_ops, V4L2_CID_HBLANK,
				       m->hts - m->width, m->hts - m->width, 1,
				       m->hts - m->width);
	if (ov->hblank)
		ov->hblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	ov->vblank = v4l2_ctrl_new_std(h, &ov5680_ctrl_ops, V4L2_CID_VBLANK,
				       vblank, OV5680_VTS_MAX - m->height, 1,
				       vblank);
	ov->exposure = v4l2_ctrl_new_std(h, &ov5680_ctrl_ops, V4L2_CID_EXPOSURE,
					 OV5680_EXPOSURE_MIN,
					 m->vts - OV5680_EXPOSURE_MARGIN,
					 OV5680_EXPOSURE_STEP,
					 m->vts - OV5680_EXPOSURE_MARGIN);
	v4l2_ctrl_new_std(h, &ov5680_ctrl_ops, V4L2_CID_ANALOGUE_GAIN,
			  OV5680_GAIN_MIN, OV5680_GAIN_MAX, 1,
			  OV5680_GAIN_DEFAULT);

	ret = v4l2_fwnode_device_parse(ov->dev, &props);
	if (!ret)
		v4l2_ctrl_new_fwnode_properties(h, &ov5680_ctrl_ops, &props);

	if (h->error) {
		ret = h->error;
		v4l2_ctrl_handler_free(h);
		return ret;
	}

	ov->sd.ctrl_handler = h;
	return 0;
}

/* ---------------------------------------------------------------------------
 * Subdev
 */

static void ov5680_fill_fmt(const struct ov5680_mode *m,
			    struct v4l2_mbus_framefmt *fmt)
{
	fmt->width = m->width;
	fmt->height = m->height;
	fmt->code = OV5680_MBUS_CODE;
	fmt->field = V4L2_FIELD_NONE;
	fmt->colorspace = V4L2_COLORSPACE_RAW;
	fmt->ycbcr_enc = V4L2_YCBCR_ENC_601;
	fmt->quantization = V4L2_QUANTIZATION_FULL_RANGE;
	fmt->xfer_func = V4L2_XFER_FUNC_NONE;
}

static int ov5680_enable_streams(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state, u32 pad,
				 u64 streams_mask)
{
	struct ov5680 *ov = to_ov5680(sd);
	const struct ov5680_mode *m = ov->mode;
	int ret;

	ret = pm_runtime_resume_and_get(ov->dev);
	if (ret)
		return ret;

	ret = cci_write(ov->regmap, OV5680_REG_SOFT_RESET, 0x01, NULL);
	if (ret)
		goto err;
	usleep_range(5000, 6000);

	ret = cci_multi_reg_write(ov->regmap, ov5680_init_regs,
				  ARRAY_SIZE(ov5680_init_regs), NULL);
	ret = ret ?: cci_multi_reg_write(ov->regmap, m->regs, m->num_regs, NULL);
	ret = ret ?: __v4l2_ctrl_handler_setup(&ov->ctrls);
	ret = ret ?: cci_write(ov->regmap, OV5680_REG_MODE_SELECT,
			       OV5680_MODE_STREAMING, NULL);
	if (ret)
		goto err;

	return 0;

err:
	pm_runtime_put(ov->dev);
	return ret;
}

static int ov5680_disable_streams(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state, u32 pad,
				  u64 streams_mask)
{
	struct ov5680 *ov = to_ov5680(sd);

	cci_write(ov->regmap, OV5680_REG_MODE_SELECT, OV5680_MODE_STANDBY, NULL);
	pm_runtime_put(ov->dev);
	return 0;
}

static int ov5680_set_fmt(struct v4l2_subdev *sd,
			  struct v4l2_subdev_state *state,
			  struct v4l2_subdev_format *fmt)
{
	struct ov5680 *ov = to_ov5680(sd);
	const struct ov5680_mode *m;

	m = v4l2_find_nearest_size(ov5680_modes, ARRAY_SIZE(ov5680_modes),
				   width, height, fmt->format.width,
				   fmt->format.height);
	ov5680_fill_fmt(m, &fmt->format);
	*v4l2_subdev_state_get_format(state, 0) = fmt->format;

	if (fmt->which == V4L2_SUBDEV_FORMAT_ACTIVE) {
		ov->mode = m;
		ov5680_update_mode_ctrls(ov);
	}

	return 0;
}

static int ov5680_enum_mbus_code(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state,
				 struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index)
		return -EINVAL;
	code->code = OV5680_MBUS_CODE;
	return 0;
}

static int ov5680_enum_frame_size(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state,
				  struct v4l2_subdev_frame_size_enum *fse)
{
	if (fse->code != OV5680_MBUS_CODE ||
	    fse->index >= ARRAY_SIZE(ov5680_modes))
		return -EINVAL;

	fse->min_width = fse->max_width = ov5680_modes[fse->index].width;
	fse->min_height = fse->max_height = ov5680_modes[fse->index].height;
	return 0;
}

static int ov5680_init_state(struct v4l2_subdev *sd,
			     struct v4l2_subdev_state *state)
{
	ov5680_fill_fmt(&ov5680_modes[0], v4l2_subdev_state_get_format(state, 0));
	return 0;
}

static const struct v4l2_subdev_video_ops ov5680_video_ops = {
	.s_stream = v4l2_subdev_s_stream_helper,
};

static const struct v4l2_subdev_pad_ops ov5680_pad_ops = {
	.enum_mbus_code = ov5680_enum_mbus_code,
	.enum_frame_size = ov5680_enum_frame_size,
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = ov5680_set_fmt,
	.enable_streams = ov5680_enable_streams,
	.disable_streams = ov5680_disable_streams,
};

static const struct v4l2_subdev_ops ov5680_subdev_ops = {
	.video = &ov5680_video_ops,
	.pad = &ov5680_pad_ops,
};

static const struct v4l2_subdev_internal_ops ov5680_internal_ops = {
	.init_state = ov5680_init_state,
};

/* ---------------------------------------------------------------------------
 * Probe
 */

static int ov5680_check_endpoint(struct ov5680 *ov)
{
	struct v4l2_fwnode_endpoint ep = { .bus_type = V4L2_MBUS_CSI2_DPHY };
	struct fwnode_handle *fw;
	int ret;

	fw = fwnode_graph_get_next_endpoint(dev_fwnode(ov->dev), NULL);
	if (!fw)
		return dev_err_probe(ov->dev, -EINVAL, "no endpoint\n");

	ret = v4l2_fwnode_endpoint_parse(fw, &ep);
	fwnode_handle_put(fw);
	if (ret)
		return dev_err_probe(ov->dev, ret, "bad endpoint\n");

	if (ep.bus.mipi_csi2.num_data_lanes != OV5680_NUM_LANES)
		return dev_err_probe(ov->dev, -EINVAL,
				     "%u data lanes; the modes are for %u\n",
				     ep.bus.mipi_csi2.num_data_lanes,
				     OV5680_NUM_LANES);
	return 0;
}

static int ov5680_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct ov5680 *ov;
	unsigned int i;
	u64 id;
	int ret;

	ov = devm_kzalloc(dev, sizeof(*ov), GFP_KERNEL);
	if (!ov)
		return -ENOMEM;
	ov->dev = dev;
	ov->mode = &ov5680_modes[0];

	ret = ov5680_check_endpoint(ov);
	if (ret)
		return ret;

	ov->regmap = devm_cci_regmap_init_i2c(client, 16);
	if (IS_ERR(ov->regmap))
		return dev_err_probe(dev, PTR_ERR(ov->regmap), "regmap\n");

	ov->xclk = devm_clk_get(dev, NULL);
	if (IS_ERR(ov->xclk))
		return dev_err_probe(dev, PTR_ERR(ov->xclk), "no xclk\n");
	ov->xclk_rate = clk_get_rate(ov->xclk);
	if (ov->xclk_rate < 6 * HZ_PER_MHZ || ov->xclk_rate > 27 * HZ_PER_MHZ)
		return dev_err_probe(dev, -EINVAL, "xclk %u Hz out of range\n",
				     ov->xclk_rate);
	for (i = 0; i < ARRAY_SIZE(ov5680_modes); i++)
		ov->link_freqs[i] = ov5680_link_freq(ov, &ov5680_modes[i]);

	for (i = 0; i < ARRAY_SIZE(ov5680_supply_names); i++)
		ov->supplies[i].supply = ov5680_supply_names[i];
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(ov->supplies), ov->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "supplies\n");

	ov->gpio_io = devm_regulator_get_optional(dev, "gpio-io");
	if (IS_ERR(ov->gpio_io)) {
		if (PTR_ERR(ov->gpio_io) != -ENODEV)
			return dev_err_probe(dev, PTR_ERR(ov->gpio_io), "gpio-io\n");
		ov->gpio_io = NULL;
	}

	ov->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ov->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ov->reset_gpio), "reset gpio\n");

	v4l2_i2c_subdev_init(&ov->sd, client, &ov5680_subdev_ops);
	ov->sd.internal_ops = &ov5680_internal_ops;

	ret = ov5680_power_on(dev);
	if (ret)
		return ret;

	ret = cci_read(ov->regmap, OV5680_REG_CHIP_ID, &id, NULL);
	if (ret || id != OV5680_CHIP_ID) {
		dev_err(dev, "chip id 0x%04llx (read %d), expected 0x%04x\n",
			id, ret, OV5680_CHIP_ID);
		ret = ret ?: -ENODEV;
		goto err_power;
	}
	dev_info(dev, "OV5680 found, xclk %u Hz\n", ov->xclk_rate);

	ret = ov5680_init_controls(ov);
	if (ret)
		goto err_power;

	ov->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	ov->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	ov->pad.flags = MEDIA_PAD_FL_SOURCE;
	ret = media_entity_pads_init(&ov->sd.entity, 1, &ov->pad);
	if (ret)
		goto err_ctrls;

	ov->sd.state_lock = ov->ctrls.lock;
	ret = v4l2_subdev_init_finalize(&ov->sd);
	if (ret)
		goto err_entity;

	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);

	ret = v4l2_async_register_subdev_sensor(&ov->sd);
	if (ret)
		goto err_pm;

	pm_runtime_idle(dev);
	return 0;

err_pm:
	pm_runtime_disable(dev);
	pm_runtime_set_suspended(dev);
	v4l2_subdev_cleanup(&ov->sd);
err_entity:
	media_entity_cleanup(&ov->sd.entity);
err_ctrls:
	v4l2_ctrl_handler_free(&ov->ctrls);
err_power:
	ov5680_power_off(dev);
	return ret;
}

static void ov5680_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct ov5680 *ov = to_ov5680(sd);

	v4l2_async_unregister_subdev(sd);
	v4l2_subdev_cleanup(sd);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(&ov->ctrls);
	pm_runtime_disable(ov->dev);
	if (!pm_runtime_status_suspended(ov->dev))
		ov5680_power_off(ov->dev);
	pm_runtime_set_suspended(ov->dev);
}

static DEFINE_RUNTIME_DEV_PM_OPS(ov5680_pm_ops, ov5680_power_off,
				 ov5680_power_on, NULL);

static const struct of_device_id ov5680_of_match[] = {
	{ .compatible = "ovti,ov5680" },
	{ }
};
MODULE_DEVICE_TABLE(of, ov5680_of_match);

static struct i2c_driver ov5680_driver = {
	.driver = {
		.name = "ov5680",
		.of_match_table = ov5680_of_match,
		.pm = pm_ptr(&ov5680_pm_ops),
	},
	.probe = ov5680_probe,
	.remove = ov5680_remove,
};
module_i2c_driver(ov5680_driver);

MODULE_DESCRIPTION("OmniVision OV5680 camera sensor (Google Glass XE)");
MODULE_LICENSE("GPL");
