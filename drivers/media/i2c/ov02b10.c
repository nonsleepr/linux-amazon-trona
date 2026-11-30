// SPDX-License-Identifier: GPL-2.0
/*
 * OmniVision OV02B10 (OV02B1B) 2 MP RAW10 sensor, 1 CSI-2 lane.
 *
 * Written for the front camera of the Amazon Fire HD 10 (2021, "trona"). Register
 * values, power sequence and paging scheme come from Amazon's vendor kernel driver
 * (drivers/misc/mediatek/imgsensor ... ov02b_mipi_raw, GPL). Single mode:
 * 24 MHz MCLK, 660 Mbps on one lane, 66 Mpix/s. Modes: 1600x1200 at 30 fps and the vendor
 * high-speed mode, a centred 1280x720 crop at up to 49.7 fps (Amazon's table says 60 fps with 1446-clock
 * lines, but no register shortens the line: it stays 1792 clocks, so 741 lines is the shortest frame).
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <linux/units.h>
#include <media/media-entity.h>
#include <media/v4l2-async.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-subdev.h>

#define OV02B10_ID			0x002b
#define OV02B10_REG_SOFT_RESET		0xfc
#define OV02B10_REG_PAGE		0xfd
#define OV02B10_REG_CHIP_ID_H		0x02
#define OV02B10_REG_CHIP_ID_L		0x03

/* page 1: timing and gain; 0xfe = 2 latches the page 1 values */
#define OV02B10_REG_LATCH		0xfe
#define OV02B10_LATCH_VAL		0x02
#define OV02B10_REG_EXPOSURE_H		0x0e
#define OV02B10_REG_EXPOSURE_L		0x0f
#define OV02B10_REG_VBLANK_H		0x14
#define OV02B10_REG_VBLANK_L		0x15
#define OV02B10_REG_ANALOG_GAIN		0x22

/* page 3: stream control, digital gain, test pattern */
#define OV02B10_REG_DIGITAL_GAIN	0x9b
#define OV02B10_REG_STREAM		0xc2
#define OV02B10_REG_STREAM_SYNC		0xfb
#define OV02B10_REG_TEST_PATTERN	0x81

#define OV02B10_WIDTH			1600	/* full window */
#define OV02B10_HEIGHT			1200
/* the sensor's frame is height + 21 lines + the dummy lines of page 1 reg 0x14/0x15 */
#define OV02B10_VBLANK_MIN		21
#define OV02B10_VBLANK_MAX		(0x7fff + OV02B10_VBLANK_MIN)
#define OV02B10_EXPOSURE_MIN		1
#define OV02B10_EXPOSURE_MARGIN		4
#define OV02B10_EXPOSURE_DEF		0x3d0
#define OV02B10_GAIN_MIN		0x10
#define OV02B10_GAIN_MAX		0xf8
#define OV02B10_GAIN_DEF		0x40
#define OV02B10_LINK_FREQ		(330 * HZ_PER_MHZ)
#define OV02B10_BITS_PER_SAMPLE		10
#define OV02B10_DATA_LANES		1

static const char * const ov02b10_supply_names[] = {
	"dovdd",	/* Digital I/O power */
	"avdd",		/* Analog power */
};

struct ov02b10_reg {
	u8 addr;
	u8 val;
};

struct ov02b10_mode {
	u32 width;
	u32 height;
	u32 hts;
	u32 vblank_def;			/* vblank for the nominal frame rate */
	struct v4l2_rect crop;
	const struct ov02b10_reg *regs;	/* written after the init table */
	unsigned int num_regs;
};

struct ov02b10 {
	struct device *dev;
	struct clk *xvclk;
	struct gpio_desc *pd_gpio;
	struct gpio_desc *rst_gpio;
	struct regulator_bulk_data supplies[ARRAY_SIZE(ov02b10_supply_names)];

	bool streaming;
	struct mutex mutex;
	struct v4l2_subdev subdev;
	struct media_pad pad;
	struct v4l2_mbus_framefmt fmt;
	struct v4l2_ctrl_handler ctrl_handler;
	struct v4l2_ctrl *exposure;
	struct v4l2_ctrl *vblank;
	struct v4l2_ctrl *hblank;
	const struct ov02b10_mode *cur_mode;
};

static inline struct ov02b10 *to_ov02b10(struct v4l2_subdev *sd)
{
	return container_of(sd, struct ov02b10, subdev);
}

/* Init sequence from the vendor driver (incl. page switches), 1600x1200 RAW10 */
static const struct ov02b10_reg ov02b10_init_regs[] = {
	{0xfc, 0x01},
	{0xfd, 0x00},
	{0xfd, 0x00},
	{0x24, 0x02},
	{0x25, 0x06},
	{0x29, 0x03},
	{0x2a, 0x34},
	{0x1e, 0x17},
	{0x33, 0x07},
	{0x35, 0x07},
	{0x4a, 0x0c},
	{0x3a, 0x05},
	{0x3b, 0x02},
	{0x3e, 0x00},
	{0x46, 0x01},
	{0x6d, 0x03},
	{0xfd, 0x01},
	{0x0e, 0x02},
	{0x0f, 0x1a},
	{0x18, 0x00},
	{0x22, 0xff},
	{0x23, 0x02},
	{0x17, 0x2c},
	{0x19, 0x20},
	{0x1b, 0x06},
	{0x1c, 0x04},
	{0x20, 0x03},
	{0x30, 0x01},
	{0x33, 0x01},
	{0x31, 0x0a},
	{0x32, 0x09},
	{0x38, 0x01},
	{0x39, 0x01},
	{0x3a, 0x01},
	{0x3b, 0x01},
	{0x4f, 0x04},
	{0x4e, 0x05},
	{0x50, 0x01},
	{0x35, 0x0c},
	{0x45, 0x2a},
	{0x46, 0x2a},
	{0x47, 0x2a},
	{0x48, 0x2a},
	{0x4a, 0x2c},
	{0x4b, 0x2c},
	{0x4c, 0x2c},
	{0x4d, 0x2c},
	{0x56, 0x3a},
	{0x57, 0x0a},
	{0x58, 0x24},
	{0x59, 0x20},
	{0x5a, 0x0a},
	{0x5b, 0xff},
	{0x37, 0x0a},
	{0x42, 0x0e},
	{0x68, 0x90},
	{0x69, 0xcd},
	{0x6a, 0x8f},
	{0x7c, 0x0a},
	{0x7d, 0x0a},
	{0x7e, 0x0a},
	{0x7f, 0x08},
	{0x83, 0x14},
	{0x84, 0x14},
	{0x86, 0x14},
	{0x87, 0x07},
	{0x88, 0x0f},
	{0x94, 0x02},
	{0x98, 0xd1},
	{0xfe, 0x02},
	{0xfd, 0x03},
	{0x97, 0x6c},
	{0x98, 0x60},
	{0x99, 0x60},
	{0x9a, 0x6c},
	{0xa1, 0x40},
	{0xb1, 0x40},
	{0xaf, 0x04},
	{0xae, 0x0d},
	{0x88, 0x5b},
	{0x89, 0x7c},
	{0xb4, 0x05},
	{0x8c, 0x40},
	{0x8e, 0x40},
	{0x90, 0x40},
	{0x92, 0x40},
	{0x9b, 0x46},
	{0xac, 0x40},
	{0xfd, 0x00},
	{0x5a, 0x15},
	{0x74, 0x01},
	{0xfd, 0x00},
	{0x50, 0x40},
	{0x52, 0xb0},
	{0xfd, 0x01},
	{0x03, 0x70},
	{0x05, 0x10},
	{0x07, 0x20},
	{0x09, 0xb0},
};

/*
 * Vendor "hs_video" table: a centred 1280x720 window (page 1 0x02-0x09: start x/y, width / 2,
 * height; page 0 0x4f-0x52: output size). The vendor table's dummy-line and latch writes at the
 * end are left to the vblank control, which writes the frame length for this mode.
 */
static const struct ov02b10_reg ov02b10_720p_regs[] = {
	{0xfd, 0x01},
	{0x02, 0x00}, {0x03, 0xc0},
	{0x04, 0x01}, {0x05, 0x00},
	{0x06, 0x02}, {0x07, 0x80},
	{0x08, 0x02}, {0x09, 0xd0},
	{0xfd, 0x00},
	{0x4f, 0x05}, {0x50, 0x00},
	{0x51, 0x02}, {0x52, 0xd0},
};

static const struct ov02b10_mode supported_modes[] = {
	{
		.width = 1600,
		.height = 1200,
		.hts = 1792,
		.vblank_def = 21,		/* 1221 lines: 30.2 fps */
		.crop = { 0, 0, 1600, 1200 },
	},
	{
		.width = 1280,
		.height = 720,
		.hts = 1792,
		.vblank_def = 21,		/* 741 lines: 49.7 fps */
		.crop = { 160, 240, 1280, 720 },
		.regs = ov02b10_720p_regs,
		.num_regs = ARRAY_SIZE(ov02b10_720p_regs),
	},
};

static const char * const ov02b10_test_pattern_menu[] = {
	"Disabled",
	"Colour Bars",
};

static const s64 link_freq_menu_items[] = { OV02B10_LINK_FREQ };

static int ov02b10_write(struct ov02b10 *s, u8 reg, u8 val)
{
	struct i2c_client *client = v4l2_get_subdevdata(&s->subdev);

	return i2c_smbus_write_byte_data(client, reg, val);
}

static int ov02b10_read(struct ov02b10 *s, u8 reg)
{
	struct i2c_client *client = v4l2_get_subdevdata(&s->subdev);

	return i2c_smbus_read_byte_data(client, reg);
}

static int ov02b10_write_array(struct ov02b10 *s, const struct ov02b10_reg *regs,
			       unsigned int n)
{
	unsigned int i;
	int ret;

	for (i = 0; i < n; i++) {
		ret = ov02b10_write(s, regs[i].addr, regs[i].val);
		if (ret < 0)
			return ret;
	}
	return 0;
}

static int ov02b10_check_sensor_id(struct ov02b10 *s)
{
	int h, l, ret;

	ret = ov02b10_write(s, OV02B10_REG_SOFT_RESET, 0x01);
	if (!ret)
		ret = ov02b10_write(s, OV02B10_REG_PAGE, 0x00);
	if (ret)
		return ret;

	h = ov02b10_read(s, OV02B10_REG_CHIP_ID_H);
	l = ov02b10_read(s, OV02B10_REG_CHIP_ID_L);
	if (h < 0 || l < 0)
		return h < 0 ? h : l;

	if (((h << 8) | l) != OV02B10_ID) {
		dev_err(s->dev, "unexpected sensor id 0x%04x\n", (h << 8) | l);
		return -EINVAL;
	}
	return 0;
}

static int ov02b10_power_on(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct ov02b10 *s = to_ov02b10(sd);
	int ret;

	gpiod_set_value_cansleep(s->rst_gpio, 1);
	gpiod_set_value_cansleep(s->pd_gpio, 1);

	/* DOVDD, then AVDD, then MCLK, then power-down off, then reset off */
	ret = regulator_bulk_enable(ARRAY_SIZE(ov02b10_supply_names), s->supplies);
	if (ret < 0) {
		dev_err(dev, "failed to enable regulators\n");
		return ret;
	}
	usleep_range(5000, 6000);

	ret = clk_prepare_enable(s->xvclk);
	if (ret < 0) {
		dev_err(dev, "failed to enable xvclk\n");
		goto disable_regulators;
	}

	gpiod_set_value_cansleep(s->pd_gpio, 0);
	usleep_range(5000, 6000);
	gpiod_set_value_cansleep(s->rst_gpio, 0);
	usleep_range(5000, 6000);

	ret = ov02b10_check_sensor_id(s);
	if (ret)
		goto disable_clk;

	return 0;

disable_clk:
	clk_disable_unprepare(s->xvclk);
disable_regulators:
	regulator_bulk_disable(ARRAY_SIZE(ov02b10_supply_names), s->supplies);
	return ret;
}

static int ov02b10_power_off(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct ov02b10 *s = to_ov02b10(sd);

	gpiod_set_value_cansleep(s->rst_gpio, 1);
	clk_disable_unprepare(s->xvclk);
	gpiod_set_value_cansleep(s->pd_gpio, 1);
	regulator_bulk_disable(ARRAY_SIZE(ov02b10_supply_names), s->supplies);
	return 0;
}

static int ov02b10_page(struct ov02b10 *s, u8 page)
{
	return ov02b10_write(s, OV02B10_REG_PAGE, page);
}

static int ov02b10_set_exposure(struct ov02b10 *s, int val)
{
	int ret = ov02b10_page(s, 1);

	if (!ret)
		ret = ov02b10_write(s, OV02B10_REG_EXPOSURE_H, val >> 8);
	if (!ret)
		ret = ov02b10_write(s, OV02B10_REG_EXPOSURE_L, val);
	if (!ret)
		ret = ov02b10_write(s, OV02B10_REG_LATCH, OV02B10_LATCH_VAL);
	return ret;
}

static int ov02b10_set_gain(struct ov02b10 *s, int val)
{
	int ret = ov02b10_page(s, 1);

	if (!ret)
		ret = ov02b10_write(s, OV02B10_REG_ANALOG_GAIN, val);
	if (!ret)
		ret = ov02b10_page(s, 3);
	if (!ret)
		ret = ov02b10_write(s, OV02B10_REG_DIGITAL_GAIN, 0x40);
	if (!ret)
		ret = ov02b10_write(s, OV02B10_REG_LATCH, OV02B10_LATCH_VAL);
	return ret;
}

static int ov02b10_set_vblank(struct ov02b10 *s, int val)
{
	u32 dummy = val - OV02B10_VBLANK_MIN;
	int ret = ov02b10_page(s, 1);

	if (!ret)
		ret = ov02b10_write(s, OV02B10_REG_VBLANK_H, (dummy >> 8) & 0x7f);
	if (!ret)
		ret = ov02b10_write(s, OV02B10_REG_VBLANK_L, dummy & 0xff);
	if (!ret)
		ret = ov02b10_write(s, OV02B10_REG_LATCH, OV02B10_LATCH_VAL);
	return ret;
}

static int ov02b10_set_test_pattern(struct ov02b10 *s, int pattern)
{
	int ret = ov02b10_page(s, 3);

	if (!ret)
		ret = ov02b10_write(s, OV02B10_REG_TEST_PATTERN, pattern ? 1 : 0);
	if (!ret)
		ret = ov02b10_write(s, OV02B10_REG_LATCH, OV02B10_LATCH_VAL);
	return ret;
}

static int ov02b10_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct ov02b10 *s = container_of(ctrl->handler, struct ov02b10, ctrl_handler);
	int ret;

	if (ctrl->id == V4L2_CID_VBLANK) {
		s64 max_expo = s->cur_mode->height + ctrl->val - OV02B10_EXPOSURE_MARGIN;

		__v4l2_ctrl_modify_range(s->exposure, s->exposure->minimum, max_expo,
					 s->exposure->step, s->exposure->default_value);
	}

	/* Values are applied only when the sensor is powered */
	if (!pm_runtime_get_if_in_use(s->dev))
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_EXPOSURE:
		ret = ov02b10_set_exposure(s, ctrl->val);
		break;
	case V4L2_CID_ANALOGUE_GAIN:
		ret = ov02b10_set_gain(s, ctrl->val);
		break;
	case V4L2_CID_VBLANK:
		ret = ov02b10_set_vblank(s, ctrl->val);
		break;
	case V4L2_CID_TEST_PATTERN:
		ret = ov02b10_set_test_pattern(s, ctrl->val);
		break;
	default:
		ret = -EINVAL;
		break;
	}

	pm_runtime_put(s->dev);
	return ret;
}

static const struct v4l2_ctrl_ops ov02b10_ctrl_ops = {
	.s_ctrl = ov02b10_set_ctrl,
};

static int ov02b10_initialize_controls(struct ov02b10 *s)
{
	struct v4l2_fwnode_device_properties props;
	struct v4l2_ctrl_handler *handler = &s->ctrl_handler;
	struct v4l2_ctrl *ctrl;
	s64 pixel_rate = OV02B10_LINK_FREQ * 2 * OV02B10_DATA_LANES;
	int ret;

	do_div(pixel_rate, OV02B10_BITS_PER_SAMPLE);

	ret = v4l2_ctrl_handler_init(handler, 10);
	if (ret)
		return ret;
	handler->lock = &s->mutex;

	ctrl = v4l2_ctrl_new_int_menu(handler, NULL, V4L2_CID_LINK_FREQ, 0, 0,
				      link_freq_menu_items);
	if (ctrl)
		ctrl->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	v4l2_ctrl_new_std(handler, NULL, V4L2_CID_PIXEL_RATE, 0, pixel_rate, 1, pixel_rate);
	s->hblank = v4l2_ctrl_new_std(handler, NULL, V4L2_CID_HBLANK,
				      s->cur_mode->hts - s->cur_mode->width,
				      s->cur_mode->hts - s->cur_mode->width, 1,
				      s->cur_mode->hts - s->cur_mode->width);
	if (s->hblank)
		s->hblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	s->vblank = v4l2_ctrl_new_std(handler, &ov02b10_ctrl_ops, V4L2_CID_VBLANK,
				      OV02B10_VBLANK_MIN, OV02B10_VBLANK_MAX, 1,
				      s->cur_mode->vblank_def);
	s->exposure = v4l2_ctrl_new_std(handler, &ov02b10_ctrl_ops, V4L2_CID_EXPOSURE,
					OV02B10_EXPOSURE_MIN,
					s->cur_mode->height + s->cur_mode->vblank_def -
					OV02B10_EXPOSURE_MARGIN,
					1, OV02B10_EXPOSURE_DEF);
	v4l2_ctrl_new_std(handler, &ov02b10_ctrl_ops, V4L2_CID_ANALOGUE_GAIN,
			  OV02B10_GAIN_MIN, OV02B10_GAIN_MAX, 1, OV02B10_GAIN_DEF);
	v4l2_ctrl_new_std_menu_items(handler, &ov02b10_ctrl_ops, V4L2_CID_TEST_PATTERN,
				     ARRAY_SIZE(ov02b10_test_pattern_menu) - 1, 0, 0,
				     ov02b10_test_pattern_menu);

	/* camera orientation / rotation from the device tree (libcamera reads them) */
	ret = v4l2_fwnode_device_parse(s->dev, &props);
	if (!ret)
		ret = v4l2_ctrl_new_fwnode_properties(handler, &ov02b10_ctrl_ops, &props);
	if (ret) {
		v4l2_ctrl_handler_free(handler);
		return ret;
	}

	if (handler->error) {
		ret = handler->error;
		dev_err(s->dev, "failed to init controls (%d)\n", ret);
		v4l2_ctrl_handler_free(handler);
		return ret;
	}

	s->subdev.ctrl_handler = handler;
	return 0;
}

static void ov02b10_fill_fmt(const struct ov02b10_mode *mode, struct v4l2_mbus_framefmt *fmt)
{
	fmt->width = mode->width;
	fmt->height = mode->height;
	fmt->field = V4L2_FIELD_NONE;
	fmt->colorspace = V4L2_COLORSPACE_RAW;
}

static int ov02b10_set_fmt(struct v4l2_subdev *sd, const struct v4l2_subdev_client_info *ci,
			   struct v4l2_subdev_state *sd_state, struct v4l2_subdev_format *fmt)
{
	struct ov02b10 *s = to_ov02b10(sd);
	struct v4l2_mbus_framefmt *mbus_fmt = &fmt->format;
	const struct ov02b10_mode *mode;
	s64 exp_max;
	int ret = 0;

	mutex_lock(&s->mutex);
	if (s->streaming && fmt->which == V4L2_SUBDEV_FORMAT_ACTIVE) {
		ret = -EBUSY;
		goto out;
	}

	mode = v4l2_find_nearest_size(supported_modes, ARRAY_SIZE(supported_modes), width, height,
				      mbus_fmt->width, mbus_fmt->height);
	mbus_fmt->code = s->fmt.code;
	ov02b10_fill_fmt(mode, mbus_fmt);
	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY) {
		*v4l2_subdev_state_get_format(sd_state, 0) = *mbus_fmt;
		goto out;
	}

	s->fmt = *mbus_fmt;
	if (mode == s->cur_mode)
		goto out;

	s->cur_mode = mode;
	/* new blanking limits, and back to the nominal frame rate of the mode */
	__v4l2_ctrl_modify_range(s->hblank, mode->hts - mode->width, mode->hts - mode->width, 1,
				 mode->hts - mode->width);
	__v4l2_ctrl_modify_range(s->vblank, OV02B10_VBLANK_MIN, OV02B10_VBLANK_MAX, 1,
				 mode->vblank_def);
	__v4l2_ctrl_s_ctrl(s->vblank, mode->vblank_def);
	exp_max = mode->height + mode->vblank_def - OV02B10_EXPOSURE_MARGIN;
	__v4l2_ctrl_modify_range(s->exposure, s->exposure->minimum, exp_max, 1,
				 min_t(s64, OV02B10_EXPOSURE_DEF, exp_max));
out:
	mutex_unlock(&s->mutex);
	return ret;
}

static int ov02b10_get_fmt(struct v4l2_subdev *sd, struct v4l2_subdev_state *sd_state,
			   struct v4l2_subdev_format *fmt)
{
	struct ov02b10 *s = to_ov02b10(sd);

	mutex_lock(&s->mutex);
	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY) {
		fmt->format = *v4l2_subdev_state_get_format(sd_state, fmt->pad);
	} else {
		fmt->format = s->fmt;
		ov02b10_fill_fmt(s->cur_mode, &fmt->format);
	}
	mutex_unlock(&s->mutex);
	return 0;
}

static int ov02b10_enum_mbus_code(struct v4l2_subdev *sd, struct v4l2_subdev_state *sd_state,
				  struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index)
		return -EINVAL;
	code->code = to_ov02b10(sd)->fmt.code;
	return 0;
}

static int ov02b10_enum_frame_sizes(struct v4l2_subdev *sd, struct v4l2_subdev_state *sd_state,
				    struct v4l2_subdev_frame_size_enum *fse)
{
	if (fse->index >= ARRAY_SIZE(supported_modes))
		return -EINVAL;
	fse->min_width = fse->max_width = supported_modes[fse->index].width;
	fse->min_height = fse->max_height = supported_modes[fse->index].height;
	return 0;
}

static int ov02b10_get_selection(struct v4l2_subdev *sd, const struct v4l2_subdev_client_info *ci,
				 struct v4l2_subdev_state *sd_state,
				 struct v4l2_subdev_selection *sel)
{
	struct ov02b10 *s = to_ov02b10(sd);

	switch (sel->target) {
	case V4L2_SEL_TGT_CROP:
		mutex_lock(&s->mutex);
		sel->r = s->cur_mode->crop;
		mutex_unlock(&s->mutex);
		return 0;
	case V4L2_SEL_TGT_CROP_DEFAULT:
	case V4L2_SEL_TGT_CROP_BOUNDS:
	case V4L2_SEL_TGT_NATIVE_SIZE:
		sel->r.top = 0;
		sel->r.left = 0;
		sel->r.width = OV02B10_WIDTH;
		sel->r.height = OV02B10_HEIGHT;
		return 0;
	}

	return -EINVAL;
}

static int ov02b10_init_state(struct v4l2_subdev *sd, struct v4l2_subdev_state *sd_state)
{
	struct v4l2_subdev_format fmt = {
		.which = V4L2_SUBDEV_FORMAT_TRY,
		.format = { .width = supported_modes[0].width, .height = supported_modes[0].height },
	};

	return ov02b10_set_fmt(sd, NULL, sd_state, &fmt);
}

static int __ov02b10_start_stream(struct ov02b10 *s)
{
	int ret;

	ret = ov02b10_write_array(s, ov02b10_init_regs, ARRAY_SIZE(ov02b10_init_regs));
	if (ret)
		return ret;

	if (s->cur_mode->regs) {
		ret = ov02b10_write_array(s, s->cur_mode->regs, s->cur_mode->num_regs);
		if (ret)
			return ret;
	}

	ret = __v4l2_ctrl_handler_setup(s->subdev.ctrl_handler);
	if (ret)
		return ret;

	ret = ov02b10_page(s, 3);
	if (!ret)
		ret = ov02b10_write(s, OV02B10_REG_STREAM, 0x01);
	if (!ret)
		ret = ov02b10_write(s, OV02B10_REG_STREAM_SYNC, 0x01);
	return ret;
}

static int __ov02b10_stop_stream(struct ov02b10 *s)
{
	int ret = ov02b10_page(s, 3);

	if (!ret)
		ret = ov02b10_write(s, OV02B10_REG_STREAM, 0x00);
	usleep_range(34000, 35000);	/* let the current frame finish */
	return ret;
}

static int ov02b10_s_stream(struct v4l2_subdev *sd, int on)
{
	struct ov02b10 *s = to_ov02b10(sd);
	int ret;

	mutex_lock(&s->mutex);
	if (s->streaming == on) {
		ret = 0;
		goto unlock;
	}

	if (on) {
		ret = pm_runtime_resume_and_get(s->dev);
		if (ret < 0)
			goto unlock;

		ret = __ov02b10_start_stream(s);
		if (ret) {
			__ov02b10_stop_stream(s);
			pm_runtime_put(s->dev);
			goto unlock;
		}
	} else {
		__ov02b10_stop_stream(s);
		pm_runtime_put(s->dev);
	}

	s->streaming = on;
	ret = 0;
unlock:
	mutex_unlock(&s->mutex);
	return ret;
}

static const struct dev_pm_ops ov02b10_pm_ops = {
	SET_RUNTIME_PM_OPS(ov02b10_power_off, ov02b10_power_on, NULL)
};

static const struct v4l2_subdev_video_ops ov02b10_video_ops = {
	.s_stream = ov02b10_s_stream,
};

static const struct v4l2_subdev_pad_ops ov02b10_pad_ops = {
	.enum_mbus_code = ov02b10_enum_mbus_code,
	.enum_frame_size = ov02b10_enum_frame_sizes,
	.get_fmt = ov02b10_get_fmt,
	.set_fmt = ov02b10_set_fmt,
	.get_selection = ov02b10_get_selection,
};

static const struct v4l2_subdev_ops ov02b10_subdev_ops = {
	.video = &ov02b10_video_ops,
	.pad = &ov02b10_pad_ops,
};

static const struct v4l2_subdev_internal_ops ov02b10_internal_ops = {
	.init_state = ov02b10_init_state,
};

static const struct media_entity_operations ov02b10_subdev_entity_ops = {
	.link_validate = v4l2_subdev_link_validate,
};

static int ov02b10_check_hwcfg(struct device *dev)
{
	struct fwnode_handle *ep;
	struct v4l2_fwnode_endpoint bus_cfg = { .bus_type = V4L2_MBUS_CSI2_DPHY };
	unsigned int j;
	int ret;

	ep = fwnode_graph_get_next_endpoint(dev_fwnode(dev), NULL);
	if (!ep)
		return -ENXIO;

	ret = v4l2_fwnode_endpoint_alloc_parse(ep, &bus_cfg);
	fwnode_handle_put(ep);
	if (ret)
		return ret;

	if (bus_cfg.bus.mipi_csi2.num_data_lanes != OV02B10_DATA_LANES) {
		dev_err(dev, "only 1 data lane is supported\n");
		ret = -EINVAL;
		goto out;
	}

	for (j = 0; j < bus_cfg.nr_of_link_frequencies; j++)
		if (bus_cfg.link_frequencies[j] == OV02B10_LINK_FREQ)
			break;
	if (j == bus_cfg.nr_of_link_frequencies) {
		dev_err(dev, "link frequency %lld not listed in DT\n", (s64)OV02B10_LINK_FREQ);
		ret = -EINVAL;
	}
out:
	v4l2_fwnode_endpoint_free(&bus_cfg);
	return ret;
}

static int ov02b10_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct ov02b10 *s;
	unsigned int i;
	int ret;

	s = devm_kzalloc(dev, sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	s->dev = dev;

	ret = ov02b10_check_hwcfg(dev);
	if (ret)
		return dev_err_probe(dev, ret, "failed to check HW configuration\n");

	v4l2_i2c_subdev_init(&s->subdev, client, &ov02b10_subdev_ops);
	s->subdev.internal_ops = &ov02b10_internal_ops;
	s->fmt.code = MEDIA_BUS_FMT_SBGGR10_1X10;

	s->xvclk = devm_v4l2_sensor_clk_get(dev, "xvclk");
	if (IS_ERR(s->xvclk))
		return dev_err_probe(dev, PTR_ERR(s->xvclk), "failed to get xvclk\n");
	if (clk_get_rate(s->xvclk) != 24 * HZ_PER_MHZ)
		dev_warn(dev, "xvclk is %lu Hz, registers are for 24 MHz\n",
			 clk_get_rate(s->xvclk));

	s->pd_gpio = devm_gpiod_get(dev, "powerdown", GPIOD_OUT_HIGH);
	if (IS_ERR(s->pd_gpio))
		return dev_err_probe(dev, PTR_ERR(s->pd_gpio), "failed to get powerdown-gpios\n");
	s->rst_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(s->rst_gpio))
		return dev_err_probe(dev, PTR_ERR(s->rst_gpio), "failed to get reset-gpios\n");

	for (i = 0; i < ARRAY_SIZE(ov02b10_supply_names); i++)
		s->supplies[i].supply = ov02b10_supply_names[i];
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(ov02b10_supply_names), s->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get regulators\n");

	mutex_init(&s->mutex);
	s->cur_mode = &supported_modes[0];

	ret = ov02b10_initialize_controls(s);
	if (ret)
		goto err_destroy_mutex;

	s->subdev.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	s->subdev.entity.ops = &ov02b10_subdev_entity_ops;
	s->subdev.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	s->pad.flags = MEDIA_PAD_FL_SOURCE;
	ret = media_entity_pads_init(&s->subdev.entity, 1, &s->pad);
	if (ret < 0)
		goto err_free_handler;

	pm_runtime_enable(dev);
	if (!pm_runtime_enabled(dev)) {
		ret = ov02b10_power_on(dev);
		if (ret < 0)
			goto err_clean_entity;
	}

	ret = v4l2_async_register_subdev(&s->subdev);
	if (ret) {
		dev_err_probe(dev, ret, "failed to register V4L2 subdev\n");
		goto err_power_off;
	}
	return 0;

err_power_off:
	if (pm_runtime_enabled(dev))
		pm_runtime_disable(dev);
	else
		ov02b10_power_off(dev);
err_clean_entity:
	media_entity_cleanup(&s->subdev.entity);
err_free_handler:
	v4l2_ctrl_handler_free(s->subdev.ctrl_handler);
err_destroy_mutex:
	mutex_destroy(&s->mutex);
	return ret;
}

static void ov02b10_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct ov02b10 *s = to_ov02b10(sd);

	v4l2_async_unregister_subdev(sd);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(sd->ctrl_handler);
	pm_runtime_disable(s->dev);
	if (!pm_runtime_status_suspended(s->dev))
		ov02b10_power_off(s->dev);
	pm_runtime_set_suspended(s->dev);
	mutex_destroy(&s->mutex);
}

static const struct of_device_id ov02b10_of_match[] = {
	{ .compatible = "ovti,ov02b10" },
	{}
};
MODULE_DEVICE_TABLE(of, ov02b10_of_match);

static struct i2c_driver ov02b10_i2c_driver = {
	.driver = {
		.name = "ov02b10",
		.pm = &ov02b10_pm_ops,
		.of_match_table = ov02b10_of_match,
	},
	.probe = ov02b10_probe,
	.remove = ov02b10_remove,
};
module_i2c_driver(ov02b10_i2c_driver);

MODULE_DESCRIPTION("OmniVision OV02B10 sensor driver");
MODULE_LICENSE("GPL v2");
