// SPDX-License-Identifier: GPL-2.0
/*
 * Sony IMX318 CMOS Image Sensor Driver
 *
 * Copyright (c) 2021, Yassine Oudjana <y.oudjana@protonmail.com>
 */
#define DEBUG

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <media/media-entity.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <media/v4l2-async.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-subdev.h>

#define IMX318_EXTCLK_RATE		24000000
#define IMX318_DEFAULT_BPP		10

#define IMX318_REG_ID			0x0016
#define IMX318_REG_MODE_SELECT		0x0100
#define IMX318_REG_HOLD			0x0104
#define IMX318_REG_EXPOSURE		0x0202
#define IMX318_REG_ANALOG_GAIN		0x0204
#define IMX318_REG_FRAME_LENGTH_LINES	0x0340

#define IMX318_EXPOSURE_MIN		0x1 // TODO

#define IMX318_MODE_STREAMING		0x01
#define IMX318_MODE_STANDBY		0x01

#define IMX318_ID			0x318

static struct {
	const char *name;
	int load;
} imx318_supply_data[] = {
	{ "vdig", 105000 },
	{ "vio", 0 },
	{ "vmipi", 105000 },
	{ "vana", 80000 }
};

#define IMX318_NUM_SUPPLIES ARRAY_SIZE(imx318_supply_data)

struct imx318_reg {
	u16 addr;
	u8 val;
};

struct imx318_reg_list {
	const struct imx318_reg *regs;
	size_t len;
};

struct imx318_mode {
	u32 width;
	u32 height;
	u32 code;
	u32 framerate;
	u32 link_freq_idx;
	u16 hblank;
	u16 vblank;
	u16 vblank_min;
	u16 vblank_max;

	const struct reg_sequence *regs;
	size_t num_regs;
};

struct imx318 {
	struct device *dev;
	struct regmap *regmap;

	struct regulator_bulk_data supplies[IMX318_NUM_SUPPLIES];
	struct gpio_desc *reset_gpio;
	struct clk *extclk;
	u32 extclk_rate;
	u8 nlanes;

	struct v4l2_subdev sd;
	struct media_pad pad;
	const struct imx318_mode *current_mode;
	struct v4l2_fract frame_interval;
	bool streaming;

	struct v4l2_ctrl_handler ctrl_handler;
	struct v4l2_ctrl *link_freq;
	struct v4l2_ctrl *pixel_rate;
	struct v4l2_ctrl *hblank;
	struct v4l2_ctrl *vblank;
	struct v4l2_ctrl *exposure;
	struct v4l2_ctrl *analog_gain;

	struct mutex lock;
};

static const struct regmap_config imx318_regmap_config = {
	.reg_bits = 16,
	.reg_stride = 2,
	.val_bits = 16,
};

static const struct reg_sequence imx318_common_init_regs[] = {
	/* EXTCLK Settings */
	{0x0136, 0x1800},

	/* Global Settings */
	{0x3066, 0x0000},
	{0x4600, 0x1b00},
	{0x46c2, 0x0000},
	{0x4876, 0x0011},
	{0x487a, 0x004d},
	{0x487e, 0x003b},
	{0x4882, 0x00b4},
	{0x4c6e, 0x005e},
	{0x5112, 0x00f4},
	{0x5114, 0x00f6},
	{0x5124, 0x00f4},
	{0x5126, 0x00f8},
	{0x51ce, 0x00f4},
	{0x51e8, 0x00f4},
	{0x5482, 0x007a},
	{0x5484, 0x007c},
	{0x5494, 0x007a},
	{0x5496, 0x007f},
	{0x5514, 0x00c3},
	{0x5516, 0x00c7},
	{0x552a, 0x007a},
	{0x5534, 0x007a},
	{0x5a34, 0x001b},
	{0x5c12, 0x0000},
	{0x5d88, 0x00b1},
	{0x5d8a, 0x002c},
	{0x5d8c, 0x0061},
	{0x5d8e, 0x00e1},
	{0x5d90, 0x004d},
	{0x5d92, 0x00b4},
	{0x5d94, 0x0041},
	{0x5d96, 0x0096},
	{0x5d98, 0x0037},
	{0x5d9a, 0x0081},
	{0x5d9c, 0x0031},
	{0x5d9e, 0x0071},
	{0x5da0, 0x002b},
	{0x5da2, 0x0064},
	{0x5da4, 0x0027},
	{0x5da6, 0x005a},
	{0x6008, 0x0003},
	{0x613a, 0x0500},
	{0x613c, 0x2300},
	{0x6142, 0x0262},
	{0x6144, 0x890a},
	{0x6146, 0x2428},
	{0x6148, 0x90a2},
	{0x614a, 0x408a},
	{0x614c, 0x0112},
	{0x614e, 0x2c98},
	{0x6150, 0xa200},
	{0x615c, 0x0037},
	{0x615e, 0xe64b},
	{0x616c, 0x4105},
	{0x616e, 0x48c5},
	{0x6174, 0xb942},
	{0x6176, 0x44c3},
	{0x6178, 0x8178},
	{0x6182, 0x1500},
	{0x6a5e, 0x0003},
	{0x9302, 0xff00},

	/* IQ Quality */
	{0x7468, 0x0300},
	{0x7b64, 0x008c},
	{0x7b66, 0x004b},
	{0x7b68, 0x008c},
	{0x7b6a, 0x004b},
	{0x7b6c, 0x008c},
	{0x7b6e, 0x004b},
	{0x7b70, 0x4000},
	{0x9804, 0x0004},
	{0x9822, 0x0300},
	{0x9842, 0x0001},
	{0x9902, 0x0001},
	{0x9904, 0x0001},
	{0x990e, 0x0000},
	{0x9944, 0x3c00},
	{0x9946, 0x003c},
	{0x994a, 0x8c1b},
	{0x994c, 0x0a8c},
	{0x994e, 0x1b0a},
	{0x9950, 0x8c50},
	{0x9952, 0x1b8c},
	{0x9954, 0x501b},
	{0x996e, 0x503c},
	{0x9970, 0x1b00},
	{0x9a08, 0x0405},
	{0x9a0a, 0x0405},
	{0x9a0c, 0x0405},
	{0x9a0e, 0x0607},
	{0x9a10, 0x0607},
	{0x9a12, 0x0707},
	{0x9a14, 0x0700},
	{0x9a2a, 0x000f},
	{0x9a2c, 0x0f0f},
	{0x9a2e, 0x0f0f},
	{0x9a36, 0x0202},
	{0x9a3e, 0x000e},
	{0x9a40, 0x0e0e},
	{0x9a42, 0x0e0f},
	{0x9a44, 0x0f00},
	{0x9a4c, 0x0f0f},
	{0x9a4e, 0x0f0f},
	{0x9a50, 0x0f00},
	{0x9a54, 0x0f0f},
	{0x9a5c, 0x0300},
	{0x9a5e, 0x0300},
	{0x9a64, 0x0e0e},
	{0x9a66, 0x0e0e},
	{0x9a6e, 0x000f},
	{0x9a70, 0x0f0f},
	{0x9a72, 0x0f0f},
	{0x9aac, 0x0606},
	{0x9aae, 0x0606},
	{0x9ab0, 0x0606},
	{0x9ab2, 0x0607},
	{0x9ab4, 0x0707},
	{0x9ab6, 0x0707},
	{0x9ab8, 0x0606},
	{0x9aba, 0x0606},
	{0x9abc, 0x0607},
	{0x9abe, 0x0707},
	{0x9ac0, 0x0707},
	{0xa000, 0x0000},
	{0xa002, 0x0000},
	{0xa004, 0x0000},
	{0xa016, 0x0010},
	{0xa018, 0x0010},
	{0xa01a, 0x0010},
	{0xa01c, 0x0035},
	{0xa022, 0x0031},
	{0xa02e, 0x0050},
	{0xa040, 0x006b},
	{0xa046, 0x0040},
	{0xa068, 0x0000},
	{0xa06a, 0x0000},
	{0xa06c, 0x0000},
	{0xa06e, 0x0000},
	{0xa070, 0x0000},
	{0xa074, 0x0050},
	{0xa076, 0x0050},
	{0xa078, 0x0050},
	{0xa07a, 0x0040},
	{0xa07c, 0x0040},
	{0xa07e, 0x0040},
	{0xa0ac, 0x0018},
	{0xa0ae, 0x1818},
	{0xa0b6, 0x0000},
	{0xa0b8, 0x0000},
	{0xa0ba, 0x0000},
	{0xa0bc, 0x002d},
	{0xa0c2, 0x002d},
	{0xa0c8, 0x0040},
	{0xa0d4, 0x002f},
	{0xa100, 0x0000},
	{0xa102, 0x0000},
	{0xa104, 0x0000},
	{0xa116, 0x0010},
	{0xa118, 0x0010},
	{0xa11a, 0x0010},
	{0xa11c, 0x0035},
	{0xa122, 0x0031},
	{0xa12e, 0x0050},
	{0xa13a, 0x0035},
	{0xa13c, 0x0035},
	{0xa13e, 0x0035},
	{0xa140, 0x006b},
	{0xa146, 0x005a},
	{0xa168, 0x3f3f},
	{0xa16a, 0x3f00},
	{0xa16c, 0x0000},
	{0xa16e, 0x3f3f},
	{0xa170, 0x3f00},
	{0xa1b6, 0x0000},
	{0xa1b8, 0x0000},
	{0xa1ba, 0x0000},
	{0xa1bc, 0x0042},
	{0xa1c2, 0x0042},
	{0xa1c8, 0x005a},
	{0xa1d4, 0x002f},
	{0xa200, 0x0000},
	{0xa202, 0x0000},
	{IMX318_REG_ANALOG_GAIN, 0x0000},
	{0xa216, 0x0010},
	{0xa218, 0x0010},
	{0xa21a, 0x0010},
	{0xa21c, 0x0035},
	{0xa222, 0x0031},
	{0xa22e, 0x0050},
	{0xa240, 0x006b},
	{0xa246, 0x0040},
	{0xa268, 0x0000},
	{0xa26a, 0x0000},
	{0xa26c, 0x0000},
	{0xa26e, 0x0000},
	{0xa270, 0x0000},
	{0xa272, 0x0000},
	{0xa274, 0x0050},
	{0xa276, 0x0050},
	{0xa278, 0x0050},
	{0xa27a, 0x0040},
	{0xa27c, 0x0040},
	{0xa27e, 0x0040},
	{0xa2b6, 0x0000},
	{0xa2b8, 0x0000},
	{0xa2ba, 0x0000},
	{0xa2bc, 0x002d},
	{0xa2d4, 0x002f},
	{0xa300, 0x0000},
	{0xa302, 0x0000},
	{0xa304, 0x0000},
	{0xa316, 0x0010},
	{0xa318, 0x0010},
	{0xa31a, 0x0010},
	{0xa31c, 0x0035},
	{0xa322, 0x0031},
	{0xa32e, 0x0050},
	{0xa340, 0x006b},
	{0xa346, 0x005a},
	{0xa368, 0x0f0f},
	{0xa36a, 0x0f30},
	{0xa36c, 0x0000},
	{0xa36e, 0x3f3f},
	{0xa370, 0x2f30},
	{0xa372, 0x0000},
	{0xa3b6, 0x0000},
	{0xa3b8, 0x0000},
	{0xa3ba, 0x0000},
	{0xa3bc, 0x0042},
	{0xa3d4, 0x002f},
	{0xa400, 0x0000},
	{0xa402, 0x0000},
	{0xa404, 0x0000},
	{0xa406, 0x0010},
	{0xa408, 0x0010},
	{0xa40a, 0x0010},
	{0xa40c, 0x0035},
	{0xa412, 0x0031},
	{0xa41e, 0x0050},
	{0xa430, 0x006b},
	{0xa436, 0x0040},
	{0xa454, 0x0000},
	{0xa456, 0x0000},
	{0xa458, 0x0000},
	{0xa45a, 0x0000},
	{0xa45c, 0x0000},
	{0xa45e, 0x0000},
	{0xa48c, 0x0018},
	{0xa48e, 0x1818},
	{0xa496, 0x0000},
	{0xa498, 0x0000},
	{0xa49a, 0x0000},
	{0xa49c, 0x002d},
	{0xa4a2, 0x002d},
	{0xa4a8, 0x0040},
	{0xa4b4, 0x002f},
	{0xa500, 0x0000},
	{0xa502, 0x0000},
	{0xa504, 0x0000},
	{0xa506, 0x0010},
	{0xa508, 0x0010},
	{0xa50a, 0x0010},
	{0xa50c, 0x0035},
	{0xa512, 0x0031},
	{0xa51e, 0x0050},
	{0xa52a, 0x0035},
	{0xa52c, 0x0035},
	{0xa52e, 0x0035},
	{0xa530, 0x006b},
	{0xa536, 0x005a},
	{0xa554, 0x3f3f},
	{0xa556, 0x3f00},
	{0xa558, 0x0000},
	{0xa55a, 0x3f3f},
	{0xa55c, 0x3f00},
	{0xa55e, 0x0000},
	{0xa596, 0x0000},
	{0xa598, 0x0000},
	{0xa59a, 0x0000},
	{0xa59c, 0x0042},
	{0xa5a2, 0x0042},
	{0xa5a8, 0x005a},
	{0xa5b4, 0x002f},
	{0xa652, 0x0084},
	{0xa65e, 0x0000},
	{0xa6b4, 0x00ff},
	{0xa6c0, 0x0000},
	{0xa74e, 0x00a0},
	{0xa752, 0x00fe},
	{0xa75c, 0x0000},
	{0xa75e, 0x0000},
	{0xa7b4, 0x00ff},
	{0xa7c0, 0x0000},
	{0xca00, 0x0100},
	{0xca12, 0x2c2c},
	{0xca14, 0x1c1c},
	{0xca16, 0x0606},
	{0xca1a, 0x0c0c},
	{0xca1c, 0x0606},
	{0xca1e, 0x0000},
	{0xca20, 0x0004},
	{0xca22, 0x0004},
	{0xca2c, 0x0010},
	{0xca2e, 0x0010},
	{0xca30, 0x0000},
	{0xca32, 0x1000},
	{0xca34, 0x0028},
	{0xca36, 0x0080},
	{0xca38, 0x0010},
	{0xca3a, 0x0010},
	{0xca3c, 0x2020},
	{0xca42, 0x0002},
	{0xca44, 0x0002},
	{0xca46, 0x0199},
	{0xca48, 0x0199},
	{0xca6c, 0x2020},
	{0xca6e, 0x2020},
	{0xca72, 0x0000},
	{0xca74, 0x0004},
	{0xca76, 0x0004},
	{0xca80, 0x0030},
	{0xca84, 0x0000},
	{0xca86, 0x1000},
	{0xca88, 0x0028},
	{0xca8a, 0x0080},
	{0xca8c, 0x0010},
	{0xca8e, 0x0010},
	{0xca90, 0x2020},
	{0xca96, 0x0002},
	{0xca98, 0x0002},
	{0xca9a, 0x0199},
	{0xca9c, 0x0199},
	{0xcaaa, 0x0028},
	{0xcaac, 0x0039},
	{0xcaae, 0x5367},
	{0xcab0, 0x4547},
	{0xcab2, 0x016b},
	{0xcab4, 0x068c},
	{0xcab6, 0x00a6},
	{0xcab8, 0x060a},
	{0xcaba, 0x0805},
	{0xcabc, 0x3373},
	{0xcabe, 0x0217},
	{0xcac0, 0x28c5},
	{0xcac2, 0x0800},
	{0xcac4, 0x250a},
	{0xcac6, 0x0000},
	{0xcac8, 0x1578},
	{0xcaca, 0x1e00},
	{0xcace, 0x0060},
	{0xcad0, 0x0028},
	{0xd01a, 0x0000},
	{0xd080, 0x0a10}
};

static const struct reg_sequence imx318_mode_5488x4112_30_regs[] = {
	{0x0110, 0x0002},
	{0x0112, 0x0a0a},
	{0x0114, 0x0300},
	{0x0342, 0x1850},
	{0x0340, 0x10b8},
	{0x0344, 0x0000},
	{0x0346, 0x0000},
	{0x0348, 0x156f},
	{0x034a, 0x100f},
	{0x31a2, 0x0000},
	{0x0220, 0x0011},
	{0x0222, 0x0100},
	{0x0380, 0x0001},
	{0x0382, 0x0001},
	{0x0384, 0x0001},
	{0x0386, 0x0001},
	{0x0900, 0x0011},
	{0x0902, 0x0000},
	{0x3010, 0x6511},
	{0x3194, 0x0100},
	{0x31a0, 0x0000},
	{0x0400, 0x0000},
	{0x0404, 0x0010},
	{0x0408, 0x0000},
	{0x040a, 0x0000},
	{0x040c, 0x1570},
	{0x040e, 0x1010},
	{0x034c, 0x1570},
	{0x034e, 0x1010},
	{0x0300, 0x0005},
	{0x0302, 0x0002},
	{0x0304, 0x0004},
	{0x0306, 0x014d},
	{0x0308, 0x000a},
	{0x030a, 0x0001},
	{0x030c, 0x0004},
	{0x030e, 0x0140},
	{0x0820, 0x1e00},
	{0x0822, 0x0000},
	{0x3030, 0x0000},
	{0x3032, 0x0000},
	{0x3034, 0x0000},
	{0x3036, 0x0000},
	{0x3038, 0x0000},
	{0x303a, 0x0000},
	{0x306c, 0x0000},
	{0x306e, 0x0d56},
	{0x6636, 0x0014},
	{0x3066, 0x0000},
	{0x7b62, 0x0000},
	{0x0202, 0x10a4},
	{0x0224, 0x01f4},
	{0x0204, 0x0000},
	{0x020e, 0x0100},
	{0x0210, 0x0100},
	{0x0212, 0x0100},
	{0x0214, 0x0100},
	{0x0216, 0x0000},
	{0x0218, 0x0100},
	{0x56fa, 0x0050},
	{0x56fe, 0x0050},
	{0x9322, 0x0010},
};

static const struct reg_sequence imx318_mode_3840x2160_30_regs[] = {
	{0x0110, 0x0002},
	{0x0112, 0x0a0a},
	{0x0114, 0x0300},
	{0x0342, 0x1cb8},
	{0x0340, 0x0c40},
	{0x0344, 0x0000},
	{0x0346, 0x0200},
	{0x0348, 0x156f},
	{0x034a, 0x0e0f},
	{0x31a2, 0x0000},
	{0x0220, 0x0011},
	{0x0222, 0x0100},
	{0x0380, 0x0001},
	{0x0382, 0x0001},
	{0x0384, 0x0001},
	{0x0386, 0x0001},
	{0x0900, 0x0011},
	{0x0902, 0x0000},
	{0x3010, 0x6511},
	{0x301c, 0x0000},
	{0x3044, 0x0001},
	{0x3194, 0x0000},
	{0x31a0, 0x0000},
	{0xd5ec, 0x3a00},
	{0x0400, 0x0002},
	{0x0404, 0x0016},
	{0x0408, 0x0068},
	{0x040a, 0x003a},
	{0x040c, 0x14a0},
	{0x040e, 0x0b9a},
	{0x034c, 0x0f00},
	{0x034e, 0x0870},
	{0x0300, 0x0005},
	{0x0302, 0x0002},
	{0x0304, 0x0004},
	{0x0306, 0x0121},
	{0x0308, 0x000a},
	{0x030a, 0x0002},
	{0x030c, 0x0004},
	{0x030e, 0x0150},
	{0x0820, 0x0fc0},
	{0x0822, 0x0000},
	{0x422e, 0x0001},
	{0x4230, 0x0000},
	{0x3030, 0x0001},
	{0x3032, 0x0000},
	{0x3038, 0x0000},
	{0x303a, 0x0000},
	{0x306c, 0x0000},
	{0x306e, 0x0d56},
	{0x6636, 0x0014},
	{0xca66, 0x3939},
	{0xca68, 0x3939},
	{0xca6a, 0x1313},
	{0xca6c, 0x2020},
	{0xca6e, 0x2020},
	{0xca70, 0x1010},
	{0x3066, 0x0000},
	{0x7b62, 0x0000},
	{0x4024, 0x0ab8},
	{0x56fa, 0x0033},
	{0x56fe, 0x0033},
	{0x6174, 0x2902},
	{0x910a, 0x0000},
	{0x9322, 0x0015},
	{0xbc60, 0x0100},
	{0x0202, 0x0c36},
	{0x0224, 0x01f4},
	{0x0204, 0x0000},
	{0x020e, 0x0100},
	{0x0210, 0x0100},
	{0x0212, 0x0100},
	{0x0214, 0x0100},
	{0x0216, 0x0000},
	{0x0218, 0x0100},
};

static const struct reg_sequence imx318_mode_2744x2056_30_regs[] = {
	{0x0112, 0x0a0a},
	{0x0114, 0x0300},
	{0x0342, 0x1cb8},
	{0x0340, 0x0880},
	{0x0344, 0x0000},
	{0x0346, 0x0000},
	{0x0348, 0x156f},
	{0x034a, 0x100f},
	{0x31a2, 0x0000},
	{0x0220, 0x0011},
	{0x0222, 0x0100},
	{0x0380, 0x0001},
	{0x0382, 0x0001},
	{0x0384, 0x0001},
	{0x0386, 0x0001},
	{0x0900, 0x0122},
	{0x0902, 0x0200},
	{0x3010, 0x6511},
	{0x301c, 0x0000},
	{0x3044, 0x0001},
	{0x3194, 0x0000},
	{0x31a0, 0x0000},
	{0xd5ec, 0x3a00},
	{0x0400, 0x0000},
	{0x0404, 0x0010},
	{0x0408, 0x0000},
	{0x040a, 0x0000},
	{0x040c, 0x0ab8},
	{0x040e, 0x0808},
	{0x034c, 0x0ab8},
	{0x034e, 0x0808},
	{0x0300, 0x0005},
	{0x0302, 0x0002},
	{0x0304, 0x0004},
	{0x0306, 0x00c8},
	{0x0308, 0x000a},
	{0x030a, 0x0002},
	{0x030c, 0x0004},
	{0x030e, 0x00fa},
	{0x0820, 0x0bb8},
	{0x0822, 0x0000},
	{0x3030, 0x0001},
	{0x3032, 0x0001},
	{0x3038, 0x0000},
	{0x303a, 0x0000},
	{0x306c, 0x0000},
	{0x306e, 0x0d56},
	{0x6636, 0x0014},
	{0x3066, 0x0000},
	{0x7b62, 0x0000},
	{0x4024, 0x0ab8},
	{0x56fa, 0x0033},
	{0x56fe, 0x0033},
	{0x6174, 0x2929},
	{0x910a, 0x0000},
	{0x9322, 0x0015},
	{0xbc60, 0x0100},
	{0x0202, 0x0876},
	{0x0224, 0x01f4},
	{0x0204, 0x0000},
	{0x020e, 0x0100},
	{0x0210, 0x0100},
	{0x0212, 0x0100},
	{0x0214, 0x0100},
	{0x0216, 0x0000},
	{0x0218, 0x0100},
};

static const struct imx318_mode imx318_modes[] = {
	{
		.width = 5488,
		.height = 4112,
		.code = MEDIA_BUS_FMT_SRGGB10_1X10,
		.framerate = 30,
		.link_freq_idx = 0,
		.hblank = 736,
		.vblank = 20,
		.vblank_min = 20,
		.vblank_max = 0xffff, // TODO
		.regs = imx318_mode_5488x4112_30_regs,
		.num_regs = ARRAY_SIZE(imx318_mode_5488x4112_30_regs)
	},
	{
		.width = 3840,
		.height = 2160,
		.code = MEDIA_BUS_FMT_SRGGB10_1X10,
		.framerate = 30,
		.link_freq_idx = 1,
		.hblank = 3512,
		.vblank = 10,
		.vblank_min = 10,
		.vblank_max = 0xffff, // TODO
		.regs = imx318_mode_3840x2160_30_regs,
		.num_regs = ARRAY_SIZE(imx318_mode_3840x2160_30_regs)
	},
	{
		.width = 2744,
		.height = 2056,
		.code = MEDIA_BUS_FMT_SRGGB10_1X10,
		.framerate = 30,
		.link_freq_idx = 2,
		.hblank = 3512,
		.vblank = 10,
		.vblank_min = 10,
		.vblank_max = 0xffff, // TODO
		.regs = imx318_mode_2744x2056_30_regs,
		.num_regs = ARRAY_SIZE(imx318_mode_2744x2056_30_regs)
	},
};

static const s64 imx318_link_freqs[] = {
	846249600,
	693600000,
	211562400
};

static inline struct imx318 *to_imx318(struct v4l2_subdev *_sd)
{
	return container_of(_sd, struct imx318, sd);
}

static u64 imx318_calc_pixel_rate(struct imx318 *imx318)
{
	s64 link_freq = imx318_link_freqs[imx318->current_mode->link_freq_idx];
	u64 pixel_rate;

	/* pixel rate = link_freq * 2 * nr_of_lanes / bits_per_sample */
	pixel_rate = link_freq * 2 * imx318->nlanes;
	do_div(pixel_rate, IMX318_DEFAULT_BPP);
	return pixel_rate;
}

static int imx318_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct imx318 *imx318 =
		container_of(ctrl->handler, struct imx318, ctrl_handler);
	int frame_length;
	int exposure;
	int ret = 0;

	/* Set controls only if sensor is in power on state */
	if (!pm_runtime_get_if_in_use(imx318->dev))
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_VBLANK:
		dev_dbg(imx318->dev, "setting vblank to %d\n", ctrl->val);
		ret = __v4l2_ctrl_modify_range(imx318->exposure,
					       IMX318_EXPOSURE_MIN,
					       ctrl->val +
					       imx318->current_mode->height -
					       imx318->current_mode->vblank_min,
					       1,
					       imx318->current_mode->height +
					       imx318->current_mode->vblank_min);
		break;
	case V4L2_CID_EXPOSURE:
		frame_length = imx318->vblank->val + imx318->current_mode->height;
		exposure = frame_length - ctrl->val;

		ret = regmap_write(imx318->regmap, IMX318_REG_HOLD, 1);
		if (ret)
			return ret;

		dev_dbg(imx318->dev, "setting frame length to %d\n", frame_length);
		ret = regmap_write(imx318->regmap, IMX318_REG_FRAME_LENGTH_LINES,
				   frame_length);
		if (ret)
			return ret;

		dev_dbg(imx318->dev, "setting exposure to %d\n", exposure);
		ret = regmap_write(imx318->regmap, IMX318_REG_EXPOSURE, exposure);
		if (ret)
			return ret;

		ret = regmap_write(imx318->regmap, IMX318_REG_HOLD, 0);
		if (ret)
			return ret;

		break;
	case V4L2_CID_ANALOGUE_GAIN:
		ret = regmap_write(imx318->regmap, IMX318_REG_HOLD, 1);
		if (ret)
			return ret;

		dev_dbg(imx318->dev, "setting analog gain to %d\n", ctrl->val);
		ret = regmap_write(imx318->regmap, IMX318_REG_ANALOG_GAIN, ctrl->val);
		if (ret)
			return ret;

		ret = regmap_write(imx318->regmap, IMX318_REG_HOLD, 0);
		if (ret)
			return ret;

		break;
	}

	return ret;
}

static const struct v4l2_ctrl_ops imx318_ctrl_ops = {
	.s_ctrl = imx318_set_ctrl,
};

static int imx318_enum_mbus_code(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *sd_state,
				 struct v4l2_subdev_mbus_code_enum *code)
{
	struct imx318 *imx318 = to_imx318(sd);

	if (code->index >= ARRAY_SIZE(imx318_modes)) {
		dev_err(imx318->dev, "Code index out of range\n");
		return -EINVAL;
	}

	code->code = imx318_modes[code->index].code;

	return 0;
}

static int imx318_enum_frame_size(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *sd_state,
				  struct v4l2_subdev_frame_size_enum *fsize)
{
	struct imx318 *imx318 = to_imx318(sd);

	if (fsize->index >= ARRAY_SIZE(imx318_modes)) {
		dev_err(imx318->dev, "Frame size index out of range\n");
		return -EINVAL;
	}

	if (fsize->code != imx318_modes[fsize->index].code) {
		dev_err(imx318->dev, "Invalid frame size mbus code\n");
		return -EINVAL;
	}


	fsize->min_width = fsize->max_width = imx318_modes[fsize->index].width;
	fsize->min_height = fsize->max_height = imx318_modes[fsize->index].height;

	return 0;
}

static void imx318_fill_pad_format(struct imx318 *imx318,
				   const struct imx318_mode *mode,
				   struct v4l2_subdev_format *fmt)
{
	/* Resolution */
	fmt->format.width = mode->width;
	fmt->format.height = mode->height;

	/* Pixel format */
	fmt->format.code = mode->code;

	/* Scan mode */
	fmt->format.field = V4L2_FIELD_NONE;

	/* Color */
	fmt->format.colorspace = V4L2_COLORSPACE_RAW;
	fmt->format.ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;

	/* Quantization */
	fmt->format.quantization = V4L2_QUANTIZATION_DEFAULT;

	/* Transfer function */
	fmt->format.xfer_func = V4L2_XFER_FUNC_NONE;
}

static int imx318_get_format(struct v4l2_subdev *sd,
			     struct v4l2_subdev_state *sd_state,
			     struct v4l2_subdev_format *fmt)
{
	struct imx318 *imx318 = to_imx318(sd);

	mutex_lock(&imx318->lock);

	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY) {
		fmt->format = *v4l2_subdev_get_try_format(&imx318->sd,
							sd_state, fmt->pad);
	} else {
		imx318_fill_pad_format(imx318, imx318->current_mode, fmt);
	}

	mutex_unlock(&imx318->lock);

	return 0;
}

static int imx318_set_format(struct v4l2_subdev *sd,
			     struct v4l2_subdev_state *sd_state,
			     struct v4l2_subdev_format *fmt)
{
	struct imx318 *imx318 = to_imx318(sd);
	const struct imx318_mode *mode;
	int ret;

	mutex_lock(&imx318->lock);

	mode = v4l2_find_nearest_size(imx318_modes, ARRAY_SIZE(imx318_modes),
					width, height,
					fmt->format.width, fmt->format.height);

	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY) {
		fmt->format = *v4l2_subdev_get_try_format(&imx318->sd,
							sd_state, fmt->pad);
	} else {
		imx318->current_mode = mode;
		imx318_fill_pad_format(imx318, imx318->current_mode, fmt);

		dev_dbg(imx318->dev, "Format set to %dx%d\n",
		fmt->format.width, fmt->format.height);

		__v4l2_ctrl_s_ctrl(imx318->link_freq, mode->link_freq_idx);
		dev_dbg(imx318->dev, "Link frequency set to %lld\n",
			imx318_link_freqs[mode->link_freq_idx]);

		__v4l2_ctrl_s_ctrl_int64(imx318->pixel_rate,
					imx318_calc_pixel_rate(imx318));

		__v4l2_ctrl_s_ctrl(imx318->hblank, mode->hblank);

		ret = __v4l2_ctrl_modify_range(imx318->vblank,
					       mode->vblank_min,
					       mode->vblank_max,
					       1,
					       mode->vblank);
		__v4l2_ctrl_s_ctrl(imx318->vblank, mode->vblank);
		if (ret)
			return (ret);
	}

	mutex_unlock(&imx318->lock);

	return 0;
}

static int imx318_get_frame_interval(struct v4l2_subdev *sd,
				   struct v4l2_subdev_frame_interval *fi)
{
	struct imx318 *imx318 = to_imx318(sd);

	dev_dbg(imx318->dev, "getting frame interval\n");

	mutex_lock(&imx318->lock);
	fi->interval = imx318->frame_interval;
	mutex_unlock(&imx318->lock);

	return 0;
}

static int imx318_set_frame_interval(struct v4l2_subdev *sd,
				   struct v4l2_subdev_frame_interval *fi)
{
	struct imx318 *imx318 = to_imx318(sd);
	const struct imx318_mode *mode;
	int ret = 0;

	if (fi->pad != 0)
		return -EINVAL;

	mutex_lock(&imx318->lock);

	if (imx318->streaming) {
		dev_err(imx318->dev,
			"Cannot set frame interval while streaming\n");
		ret = -EBUSY;
		goto out;
	}

	mode = imx318->current_mode;

	fi->interval.denominator = mode->framerate;
	fi->interval.numerator = 1;

	imx318->frame_interval = fi->interval;
out:
	mutex_unlock(&imx318->lock);
	return ret;
}

static int imx318_start_streaming(struct imx318 *imx318)
{
	int ret;
	unsigned int val[8];
	unsigned int i, j;

	mutex_lock(&imx318->lock);

	ret = regmap_multi_reg_write(imx318->regmap,
				imx318_common_init_regs,
				ARRAY_SIZE(imx318_common_init_regs));
	if (ret)
		goto error;

	/* Configue mode */
	ret = regmap_multi_reg_write(imx318->regmap,
				imx318->current_mode->regs,
				imx318->current_mode->num_regs);
	if (ret) {
		dev_err(imx318->dev, "Failed to configure mode: %d\n", ret);
		goto error;
	}

	/* Wait for sensor to become ready after configuration */
	usleep_range(10000, 11000);

	/* Start streaming */
	ret = regmap_write(imx318->regmap,
			IMX318_REG_MODE_SELECT, IMX318_MODE_STREAMING);
	if (ret) {
		dev_err(imx318->dev, "Failed to start streaming: %d\n", ret);
		goto error;
	}

	mutex_unlock(&imx318->lock);

	dev_dbg(imx318->dev, "Started streaming\n");

	for (i = 0; i < 0xffff; i += 8) {
		for (j = 0; j < 8; ++j)
			val[j] = i2c_smbus_read_byte_data(to_i2c_client(imx318->dev), i+j);
		dev_info(imx318->dev, "%04x: %02x %02x %02x %02x %02x %02x %02x %02x\n",
			 i, val[0], val[1], val[2], val[3], val[4], val[5], val[6], val[7]);
	}

	return 0;
error:
	mutex_unlock(&imx318->lock);

	return ret;
}

static int imx318_stop_streaming(struct imx318 *imx318)
{
	int ret;

	/* Stop streaming */
	ret = regmap_write(imx318->regmap,
			IMX318_REG_MODE_SELECT, IMX318_MODE_STANDBY);
	if (ret)
		dev_err(imx318->dev, "Failed to stop streaming: %d\n", ret);
	else
		dev_dbg(imx318->dev, "Stopped streaming\n");

	return ret;
}

static int imx318_set_stream(struct v4l2_subdev *sd, int enable)
{
	struct imx318 *imx318 = to_imx318(sd);
	int ret;

	dev_dbg(imx318->dev, "%sabling streaming\n", enable ? "En" : "Dis");

	/* Do nothing if streaming state didn't change */
	if (imx318->streaming == enable) {
		dev_dbg(imx318->dev, "stream is already %sabled\n",
			enable ? "en" : "dis");
		return 0;
	}

	if (enable) {
		ret = pm_runtime_get_sync(imx318->dev);
		if (ret) {
			pm_runtime_put_noidle(imx318->dev);
			return ret;
		}

		ret = imx318_start_streaming(imx318);
		if (ret)
			goto err_rpm_put;
	} else {
		ret = imx318_stop_streaming(imx318);
		if (ret)
			goto err_rpm_put;
		pm_runtime_put(imx318->dev);
	}

	imx318->streaming = enable;

	return 0;

err_rpm_put:
	pm_runtime_put(imx318->dev);
	return ret;
}

static const struct v4l2_subdev_video_ops imx318_video_ops = {
	.g_frame_interval = imx318_get_frame_interval,
	.s_frame_interval = imx318_set_frame_interval,
	.s_stream = imx318_set_stream,
};

static const struct v4l2_subdev_pad_ops imx318_pad_ops = {
	.enum_mbus_code = imx318_enum_mbus_code,
	.enum_frame_size = imx318_enum_frame_size,
	.get_fmt = imx318_get_format,
	.set_fmt = imx318_set_format,
};

static const struct v4l2_subdev_ops imx318_subdev_ops = {
	.video = &imx318_video_ops,
	.pad = &imx318_pad_ops,
};

static int imx318_init_regulators(struct imx318 *imx318)
{
	unsigned int i;
	int ret;

	for (i = 0; i < IMX318_NUM_SUPPLIES; ++i)
		imx318->supplies[i].supply = imx318_supply_data[i].name;

	ret = devm_regulator_bulk_get(imx318->dev, IMX318_NUM_SUPPLIES,
				       imx318->supplies);
	if (ret)
		return ret;

	/* Configure loads */
	for (i = 0; i < IMX318_NUM_SUPPLIES; ++i) {
		if (!imx318_supply_data[i].load)
			continue;

		ret = regulator_set_load(imx318->supplies[i].consumer,
					imx318_supply_data[i].load);
		if (ret) {
			dev_err(imx318->dev, "Failed to set load for %s supply: %d\n",
				imx318_supply_data[i].name, ret);
			return ret;
		}
	}

	return 0;
}

static int imx318_power_on(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct imx318 *imx318 = to_imx318(sd);
	int ret;

	gpiod_set_value_cansleep(imx318->reset_gpio, 1);

	ret = regulator_bulk_enable(IMX318_NUM_SUPPLIES, imx318->supplies);
	if (ret) {
		dev_err(imx318->dev, "Failed to enable regulators: %d\n", ret);
		regulator_bulk_disable(IMX318_NUM_SUPPLIES, imx318->supplies);
		return ret;
	}

	ret = clk_prepare_enable(imx318->extclk);
	if (ret < 0) {
		dev_err(imx318->dev, "Failed to enable external clock: %d\n", ret);
		return ret;
	}

	gpiod_set_value_cansleep(imx318->reset_gpio, 0);

	/* Wait for sensor to power on */
	usleep_range(19000, 20000);

	dev_dbg(imx318->dev, "Powered on\n");

	return ret;
}

static int imx318_power_off(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct imx318 *imx318 = to_imx318(sd);
	int ret;

	gpiod_set_value_cansleep(imx318->reset_gpio, 1);

	clk_disable_unprepare(imx318->extclk);

	ret = regulator_bulk_disable(IMX318_NUM_SUPPLIES, imx318->supplies);
	if (ret)
		return ret;

	dev_dbg(imx318->dev, "Powered off\n");

	return 0;
}

static const struct dev_pm_ops imx318_pm_ops = {
	SET_RUNTIME_PM_OPS(imx318_power_off, imx318_power_on, NULL)
};

static int imx318_parse_fwnode(struct imx318 *imx318)
{
	struct fwnode_handle *fwnode = dev_fwnode(imx318->dev);
	struct fwnode_handle *endpoint;
	struct v4l2_fwnode_endpoint bus_cfg = {
		.bus_type = V4L2_MBUS_CSI2_CPHY,
	};
	int ret;

	ret = fwnode_property_read_u32(fwnode, "clock-frequency",
					&imx318->extclk_rate);
	if (ret) {
		dev_err(imx318->dev, "Failed to read external clock frequency\n");
		return -EINVAL;
	}

	endpoint = fwnode_graph_get_next_endpoint(fwnode, NULL);
	if (!endpoint) {
		dev_err(imx318->dev, "Failed to get endpoint node:\n");
		return -EINVAL;
	}

	ret = v4l2_fwnode_endpoint_alloc_parse(endpoint, &bus_cfg);
	if (ret)
		dev_err(imx318->dev, "Failed to parse endpoint node: %d\n", ret);

	imx318->nlanes = bus_cfg.bus.mipi_csi2.num_data_lanes;
	/* TODO: Find minimum nlanes */
	if (imx318->nlanes != 4) {
		dev_err(imx318->dev, "Invalid data lanes: %d\n", imx318->nlanes);
		ret = -EINVAL;
	}

	v4l2_fwnode_endpoint_free(&bus_cfg);
	fwnode_handle_put(endpoint);

	return ret;
}

static int imx318_probe(struct i2c_client *client)
{
	struct imx318 *imx318;
	u32 id;
	int frame_length;
	int ret;

	imx318 = devm_kzalloc(&client->dev, sizeof(*imx318), GFP_KERNEL);
	if (!imx318)
		return -ENOMEM;

	imx318->dev = &client->dev;

	ret = imx318_parse_fwnode(imx318);
	if (ret)
		return ret;

	imx318->extclk = devm_clk_get(imx318->dev, NULL);
	if (IS_ERR(imx318->extclk)) {
		ret = PTR_ERR(imx318->extclk);
		dev_err(imx318->dev, "Failed to get external clock: %d\n", ret);
		return ret;
	}

	ret = clk_set_rate(imx318->extclk, imx318->extclk_rate);
	if (ret) {
		dev_err(imx318->dev, "Failed to set external clock rate: %d\n", ret);
		return ret;
	}

	imx318->extclk_rate = clk_get_rate(imx318->extclk);
	/*
	 * Sensor might still work with a slightly mismatched input clock rate.
	 * Warn and proceed.
	 */
	if (imx318->extclk_rate != IMX318_EXTCLK_RATE)
		dev_warn(imx318->dev, "External clock rate mismatch\n");

	ret = imx318_init_regulators(imx318);
	if (ret) {
		dev_err(imx318->dev, "Failed to initialize regulators: %d\n", ret);
		return ret;
	}

	imx318->reset_gpio = devm_gpiod_get_optional(imx318->dev, "reset",
						   GPIOD_OUT_LOW);
	if (IS_ERR(imx318->reset_gpio)) {
		ret = PTR_ERR(imx318->reset_gpio);
		dev_err(imx318->dev, "Failed to get reset gpio: %d\n", ret);
		return ret;
	}

	imx318->regmap = devm_regmap_init_i2c(client, &imx318_regmap_config);
	if (IS_ERR(imx318->regmap)) {
		ret = PTR_ERR(imx318->regmap);
		dev_err(imx318->dev, "Failed to initialize regmap: %d\n", ret);
		return ret;
	}

	/* Default mode */
	imx318->current_mode = &imx318_modes[0];
	imx318->frame_interval.denominator = imx318->current_mode->framerate;
	imx318->frame_interval.numerator = 1;
	imx318->streaming = false;

	v4l2_i2c_subdev_init(&imx318->sd, client, &imx318_subdev_ops);

	/* Sensor must be powered on to read the ID register */
	ret = imx318_power_on(imx318->dev);
	if (ret) {
		dev_err(imx318->dev, "Failed to power on sensor: %d\n", ret);
		return ret;
	}

	ret = regmap_read(imx318->regmap, IMX318_REG_ID, &id);
	if (ret) {
		dev_err(imx318->dev, "Failed to read ID register: %d\n", ret);
		goto power_off;
	}
	else {
		dev_dbg(imx318->dev, "Sensor ID: 0x%x\n", id);
		if(id != IMX318_ID) {
			dev_err(imx318->dev, "Sensor ID mismatch\n");
			ret = -EINVAL;
			goto power_off;
		}
	}

	/* Add V4L2 controls */
	v4l2_ctrl_handler_init(&imx318->ctrl_handler, 3);
	imx318->pixel_rate = v4l2_ctrl_new_std(&imx318->ctrl_handler,
						NULL,
						V4L2_CID_PIXEL_RATE, 0,
						INT_MAX, 1,
						imx318_calc_pixel_rate(imx318));
	imx318->hblank = v4l2_ctrl_new_std(&imx318->ctrl_handler,
						NULL,
						V4L2_CID_HBLANK,
						0, 0xffff, 1,
						imx318->current_mode->hblank);
	imx318->vblank = v4l2_ctrl_new_std(&imx318->ctrl_handler,
						NULL,
						V4L2_CID_VBLANK,
						imx318->current_mode->vblank_min,
						imx318->current_mode->vblank_max,
						1,
						imx318->current_mode->vblank);
	imx318->link_freq = v4l2_ctrl_new_int_menu(&imx318->ctrl_handler,
						NULL,
						V4L2_CID_LINK_FREQ,
						ARRAY_SIZE(imx318_link_freqs) - 1,
						imx318->current_mode->link_freq_idx,
						imx318_link_freqs);
	// frame_length = imx318->vblank->val + imx318->current_mode->height;
	// dev_dbg(imx318->dev, "frame length %d\n", frame_length);
	imx318->exposure = v4l2_ctrl_new_std(&imx318->ctrl_handler,
						&imx318_ctrl_ops,
						V4L2_CID_EXPOSURE,
						IMX318_EXPOSURE_MIN,
						0x10a4,
						1,
						0x10a4);
	imx318->analog_gain = v4l2_ctrl_new_std(&imx318->ctrl_handler,
						&imx318_ctrl_ops,
						V4L2_CID_ANALOGUE_GAIN,
						0,
						511,
						1,
						0);
	ret = imx318->ctrl_handler.error;
	if (ret) {
		dev_err(imx318->dev, "Failed to initialize controls: %d\n", ret);
		goto free_ctrl;
	}
	imx318->pixel_rate->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	imx318->link_freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	imx318->hblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	imx318->sd.ctrl_handler = &imx318->ctrl_handler;
	mutex_init(&imx318->lock);
	imx318->ctrl_handler.lock = &imx318->lock;

	imx318->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	imx318->pad.flags = MEDIA_PAD_FL_SOURCE;
	imx318->sd.dev = imx318->dev;
	imx318->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;

	ret = media_entity_pads_init(&imx318->sd.entity, 1, &imx318->pad);
	if (ret) {
		dev_err(imx318->dev,
			"Failed to register media entity pads: %d\n", ret);
		goto free_ctrl;
	}

	ret = v4l2_async_register_subdev_sensor(&imx318->sd);
	if (ret) {
		dev_err(imx318->dev,
			"Failed to register V4L2 sensor: %d\n", ret);
		goto free_entity;
	}

	/* Enable runtime PM and turn off the device */
	pm_runtime_set_active(imx318->dev);
	pm_runtime_enable(imx318->dev);
	pm_runtime_idle(imx318->dev);

	return 0;

free_entity:
	media_entity_cleanup(&imx318->sd.entity);
free_ctrl:
	v4l2_ctrl_handler_free(&imx318->ctrl_handler);
	mutex_destroy(&imx318->lock);

	pm_runtime_disable(imx318->dev);
power_off:
	imx318_power_off(imx318->dev);

	return ret;
}

static void imx318_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct imx318 *imx318 = to_imx318(sd);

	v4l2_async_unregister_subdev(&imx318->sd);
	media_entity_cleanup(&imx318->sd.entity);
	v4l2_ctrl_handler_free(&imx318->ctrl_handler);

	pm_runtime_disable(&client->dev);
	if (!pm_runtime_status_suspended(imx318->dev))
		imx318_power_off(imx318->dev);
	pm_runtime_set_suspended(&client->dev);

	mutex_destroy(&imx318->lock);
}

static const struct of_device_id imx318_of_match[] = {
	{ .compatible = "sony,imx318" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, imx318_of_match);

static struct i2c_driver imx318_i2c_driver = {
	.probe_new  = imx318_probe,
	.remove = imx318_remove,
	.driver = {
		.name  = "imx318",
		.pm = &imx318_pm_ops,
		.of_match_table = of_match_ptr(imx318_of_match),
	},
};

module_i2c_driver(imx318_i2c_driver);

MODULE_AUTHOR("Yassine Oudjana <y.oudjana@protonmail.com>");
MODULE_DESCRIPTION("Sony IMX318 CMOS Image Sensor Driver");
MODULE_LICENSE("GPL v2");
