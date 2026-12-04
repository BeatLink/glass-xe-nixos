// SPDX-License-Identifier: GPL-2.0-only
/*
 * Google Glass Explorer Edition ("notle") LCoS display.
 *
 * The OMAP drives 24-bit DPI into a Lattice iCE40 FPGA, which runs the LCoS
 * panel field-sequentially and drives its red, green and blue LEDs. The FPGA
 * registers are on SPI (this device); the LCoS panel has its own registers on
 * i2c (address 0x49 on the bus given by google,panel-i2c-bus). The bootloader
 * loads the FPGA bitstream.
 *
 * Ported from the stock 3.4 driver (kernel/omap, branch glass-omap-xrx13b,
 * drivers/video/omap2/displays/panel-notle-dpi.c): power sequences, gamma,
 * LED limits. The LED schedule is simplified to the diagonal of the stock
 * matrix (each LED lit only in its own colour field).
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/media-bus-format.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/spi/spi.h>

#include <drm/drm_connector.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>

/* FPGA registers (SPI mode 3: write {reg | 0x80, val}, read {reg, x}) */
#define FPGA_REVISION		0x00
#define FPGA_PIPELINE		0x01	/* 0 video, 1..7 test patterns */
#define FPGA_LCOS		0x03
#define FPGA_LCOS_DISP_ENB	BIT(0)
#define FPGA_BACKLIGHT		0x10
#define FPGA_BACKLIGHT_LEDEN	BIT(4)

/* LED PWM matrix: [colour field][LED], 16-bit big endian, value = ticks - on */
static const u8 fpga_led_reg[4][3] = {
	{ 0x11, 0x17, 0x23 },
	{ 0x19, 0x13, 0x25 },
	{ 0x1b, 0x27, 0x15 },
	{ 0x29, 0x2b, 0x2d },	/* mono */
};

#define PANEL_I2C_ADDR		0x49

/* Stock register values, board V1.5 */
static const u8 panel_init[][2] = {
	{ 0x00, 0x85 }, { 0x01, 0xc3 }, { 0x02, 0xc3 }, { 0x13, 0x45 },
	{ 0x14, 0x80 }, { 0x15, 0x55 }, { 0x16, 0x55 }, { 0x17, 0x04 },
	{ 0x18, 0x48 }, { 0x19, 0x12 }, { 0x1a, 0xe9 },
};

#define PANEL_GAMMA_REG		0x21
static const u8 panel_gamma_v1_5[8][3] = {	/* R+ G+ B+; R- G- B- = 255 - x */
	{ 0, 0, 0 }, { 83, 84, 83 }, { 121, 120, 113 }, { 143, 137, 127 },
	{ 155, 150, 141 }, { 168, 159, 149 }, { 190, 185, 168 },
	{ 240, 225, 205 },
};

/*
 * 640x360 at 86.4 MHz: what stock ran (it asked for 85.333 MHz and got 86.4).
 * htotal 728, vtotal 380: ~312 Hz DPI frames, one colour field each.
 */
static const struct drm_display_mode notle_mode = {
	.clock = 86400,
	.hdisplay = 640,
	.hsync_start = 640 + 10,
	.hsync_end = 640 + 10 + 68,
	.htotal = 640 + 10 + 68 + 10,
	.vdisplay = 360,
	.vsync_start = 360 + 5,
	.vsync_end = 360 + 5 + 10,
	.vtotal = 360 + 5 + 10 + 5,
	.flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_PVSYNC,
	.width_mm = 0,
	.height_mm = 0,
};

/* PWM ticks per field: (htotal * vtotal) >> 7, as the FPGA counts */
#define LED_TICKS		((728 * 380) >> 7)

/*
 * On-time per field at full brightness: the stock formula with its colour mix
 * (25.25 / 50.51 / 24.24 %) and board limits (red 63, green 96, blue 96 mW,
 * 76 mW total), green capped at a whole field.
 */
static const unsigned int led_max_on[3] = { 1975, LED_TICKS, 1244 };

#define NOTLE_MAX_BRIGHTNESS	255
#define NOTLE_DEFAULT_BRIGHTNESS 255	/* full; glass-display auto adjusts it when enabled */

struct notle_display {
	struct drm_panel panel;
	struct spi_device *spi;
	struct i2c_client *panel_i2c;
	struct backlight_device *backlight;
	struct mutex lock;		/* FPGA register sequences, state below */
	bool prepared;
	u8 revision;
	u8 tx[2] ____cacheline_aligned;
	u8 rx[2];
};

static inline struct notle_display *to_notle(struct drm_panel *panel)
{
	return container_of(panel, struct notle_display, panel);
}

static int fpga_write(struct notle_display *nd, u8 reg, u8 val)
{
	nd->tx[0] = reg | 0x80;
	nd->tx[1] = val;
	return spi_write(nd->spi, nd->tx, 2);
}

static int fpga_read(struct notle_display *nd, u8 reg)
{
	struct spi_transfer xfer = {
		.tx_buf = nd->tx,
		.rx_buf = nd->rx,
		.len = 2,
	};
	int ret;

	nd->tx[0] = reg & 0x7f;
	nd->tx[1] = 0;
	ret = spi_sync_transfer(nd->spi, &xfer, 1);
	return ret < 0 ? ret : nd->rx[1];
}

static int fpga_update(struct notle_display *nd, u8 reg, u8 mask, u8 val)
{
	int old = fpga_read(nd, reg);

	if (old < 0)
		return old;
	return fpga_write(nd, reg, (old & ~mask) | (val & mask));
}

static int panel_write(struct notle_display *nd, u8 reg, u8 val)
{
	return i2c_smbus_write_byte_data(nd->panel_i2c, reg, val);
}

static int notle_set_leds(struct notle_display *nd, unsigned int brightness)
{
	int field, led, ret = 0;

	for (field = 0; field < 4; field++) {
		for (led = 0; led < 3; led++) {
			unsigned int on = 0;
			u16 val;

			if (field == led)
				on = led_max_on[led] * brightness / NOTLE_MAX_BRIGHTNESS;
			val = LED_TICKS - on;
			ret |= fpga_write(nd, fpga_led_reg[field][led], val >> 8);
			ret |= fpga_write(nd, fpga_led_reg[field][led] + 1, val & 0xff);
		}
	}

	ret |= fpga_update(nd, FPGA_BACKLIGHT, FPGA_BACKLIGHT_LEDEN,
			   brightness ? FPGA_BACKLIGHT_LEDEN : 0);
	return ret ? -EIO : 0;
}

static int notle_bl_update_status(struct backlight_device *bl)
{
	struct notle_display *nd = bl_get_data(bl);
	int ret = 0;

	mutex_lock(&nd->lock);
	if (nd->prepared)
		ret = notle_set_leds(nd, backlight_get_brightness(bl));
	mutex_unlock(&nd->lock);

	return ret;
}

static const struct backlight_ops notle_bl_ops = {
	.options = BL_CORE_SUSPENDRESUME,
	.update_status = notle_bl_update_status,
};

static int notle_prepare(struct drm_panel *panel)
{
	struct notle_display *nd = to_notle(panel);
	int i, j, ret = 0;

	mutex_lock(&nd->lock);

	for (i = 0; i < ARRAY_SIZE(panel_init); i++)
		ret |= panel_write(nd, panel_init[i][0], panel_init[i][1]);
	for (i = 0; i < ARRAY_SIZE(panel_gamma_v1_5); i++) {
		for (j = 0; j < 3; j++) {
			u8 p = panel_gamma_v1_5[i][j];

			ret |= panel_write(nd, PANEL_GAMMA_REG + 6 * i + j, p);
			ret |= panel_write(nd, PANEL_GAMMA_REG + 6 * i + 3 + j, 255 - p);
		}
	}

	/* Stock order: LCoS enable, panel on, LCoS enable again */
	ret |= fpga_write(nd, FPGA_LCOS, FPGA_LCOS_DISP_ENB);
	usleep_range(5000, 6000);
	ret |= panel_write(nd, 0x00, 0x81);
	ret |= fpga_write(nd, FPGA_LCOS, FPGA_LCOS_DISP_ENB);
	usleep_range(4000, 5000);
	ret |= fpga_write(nd, FPGA_PIPELINE, 0);

	if (!ret)
		nd->prepared = true;
	mutex_unlock(&nd->lock);

	if (ret)
		dev_err(&nd->spi->dev, "panel power-on failed\n");
	return ret ? -EIO : 0;
}

static int notle_unprepare(struct drm_panel *panel)
{
	struct notle_display *nd = to_notle(panel);

	mutex_lock(&nd->lock);
	nd->prepared = false;
	fpga_update(nd, FPGA_BACKLIGHT, FPGA_BACKLIGHT_LEDEN, 0);
	panel_write(nd, 0x00, 0x85);
	usleep_range(5000, 6000);
	panel_write(nd, 0x00, 0x81);
	usleep_range(4000, 5000);
	fpga_write(nd, FPGA_LCOS, 0);
	mutex_unlock(&nd->lock);

	return 0;
}

static int notle_get_modes(struct drm_panel *panel,
			   struct drm_connector *connector)
{
	static const u32 bus_format = MEDIA_BUS_FMT_RGB888_1X24;
	struct drm_display_mode *mode;

	mode = drm_mode_duplicate(connector->dev, &notle_mode);
	if (!mode)
		return -ENOMEM;

	mode->type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
	drm_mode_set_name(mode);
	drm_mode_probed_add(connector, mode);

	connector->display_info.bpc = 8;
	connector->display_info.bus_flags = DRM_BUS_FLAG_DE_HIGH |
					    DRM_BUS_FLAG_PIXDATA_DRIVE_POSEDGE;
	drm_display_info_set_bus_formats(&connector->display_info, &bus_format, 1);

	return 1;
}

static const struct drm_panel_funcs notle_panel_funcs = {
	.prepare = notle_prepare,
	.unprepare = notle_unprepare,
	.get_modes = notle_get_modes,
};

static ssize_t test_pattern_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct notle_display *nd = spi_get_drvdata(to_spi_device(dev));
	int val;

	mutex_lock(&nd->lock);
	val = fpga_read(nd, FPGA_PIPELINE);
	mutex_unlock(&nd->lock);

	return val < 0 ? val : sysfs_emit(buf, "%d\n", val & 0x07);
}

static ssize_t test_pattern_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct notle_display *nd = spi_get_drvdata(to_spi_device(dev));
	unsigned int val;
	int ret;

	ret = kstrtouint(buf, 0, &val);
	if (ret)
		return ret;
	if (val > 7)
		return -EINVAL;

	mutex_lock(&nd->lock);
	ret = fpga_update(nd, FPGA_PIPELINE, 0x07, val);
	mutex_unlock(&nd->lock);

	return ret ? ret : count;
}
static DEVICE_ATTR_RW(test_pattern);

static ssize_t fpga_revision_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct notle_display *nd = spi_get_drvdata(to_spi_device(dev));

	return sysfs_emit(buf, "0x%02x\n", nd->revision);
}
static DEVICE_ATTR_RO(fpga_revision);

static struct attribute *notle_attrs[] = {
	&dev_attr_test_pattern.attr,
	&dev_attr_fpga_revision.attr,
	NULL,
};
ATTRIBUTE_GROUPS(notle);

static void notle_put_adapter(void *adap)
{
	i2c_put_adapter(adap);
}

static int notle_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.max_brightness = NOTLE_MAX_BRIGHTNESS,
		.brightness = NOTLE_DEFAULT_BRIGHTNESS,
	};
	struct device_node *bus_np;
	struct i2c_adapter *adap;
	struct notle_display *nd;
	int ret;

	nd = devm_drm_panel_alloc(dev, struct notle_display, panel,
				  &notle_panel_funcs, DRM_MODE_CONNECTOR_DPI);
	if (IS_ERR(nd))
		return PTR_ERR(nd);

	nd->spi = spi;
	mutex_init(&nd->lock);
	spi_set_drvdata(spi, nd);

	spi->mode = SPI_MODE_3;
	spi->bits_per_word = 8;
	ret = spi_setup(spi);
	if (ret)
		return dev_err_probe(dev, ret, "SPI setup failed\n");

	ret = fpga_read(nd, FPGA_REVISION);
	if (ret < 0)
		return dev_err_probe(dev, ret, "cannot read the FPGA\n");
	if (ret == 0x00 || ret == 0xff)
		return dev_err_probe(dev, -ENODEV,
				     "FPGA not configured (revision 0x%02x); the bootloader loads it\n",
				     ret);
	nd->revision = ret;

	bus_np = of_parse_phandle(dev->of_node, "google,panel-i2c-bus", 0);
	if (!bus_np)
		return dev_err_probe(dev, -EINVAL, "missing google,panel-i2c-bus\n");
	adap = of_get_i2c_adapter_by_node(bus_np);
	of_node_put(bus_np);
	if (!adap)
		return -EPROBE_DEFER;
	ret = devm_add_action_or_reset(dev, notle_put_adapter, adap);
	if (ret)
		return ret;

	nd->panel_i2c = devm_i2c_new_dummy_device(dev, adap, PANEL_I2C_ADDR);
	if (IS_ERR(nd->panel_i2c))
		return dev_err_probe(dev, PTR_ERR(nd->panel_i2c),
				     "cannot attach the panel at 0x%02x\n",
				     PANEL_I2C_ADDR);

	nd->backlight = devm_backlight_device_register(dev, "notle-display", dev,
						       nd, &notle_bl_ops, &props);
	if (IS_ERR(nd->backlight))
		return dev_err_probe(dev, PTR_ERR(nd->backlight),
				     "cannot register the backlight\n");
	nd->panel.backlight = nd->backlight;

	drm_panel_add(&nd->panel);

	dev_info(dev, "LCoS display, FPGA revision 0x%02x\n", nd->revision);
	return 0;
}

static void notle_remove(struct spi_device *spi)
{
	struct notle_display *nd = spi_get_drvdata(spi);

	drm_panel_remove(&nd->panel);
}

static const struct of_device_id notle_of_match[] = {
	{ .compatible = "google,notle-display" },
	{ }
};
MODULE_DEVICE_TABLE(of, notle_of_match);

static const struct spi_device_id notle_spi_ids[] = {
	{ "notle-display" },
	{ }
};
MODULE_DEVICE_TABLE(spi, notle_spi_ids);

static struct spi_driver notle_driver = {
	.driver = {
		.name = "notle-display",
		.of_match_table = notle_of_match,
		.dev_groups = notle_groups,
	},
	.id_table = notle_spi_ids,
	.probe = notle_probe,
	.remove = notle_remove,
};
module_spi_driver(notle_driver);

MODULE_DESCRIPTION("Google Glass (notle) LCoS display: iCE40 FPGA + panel");
MODULE_LICENSE("GPL");
