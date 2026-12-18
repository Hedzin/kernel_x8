// SPDX-License-Identifier: GPL-2.0
/*
 * X8 handheld console: Ilitek ILI9806E 480x800 RGB (DPI) panel.
 *
 * The panel is driven over a parallel RGB666 interface; its init sequence
 * is sent over a 9-bit SPI-like bit-banged bus (D/C as the 9th bit) on
 * PE8 (SDO), PE9 (SCK), PE10 (CSB), matching board/sunxi/x8_lcd.c in
 * U-Boot. PD12 (lcd_spi_rs) is held high by a GPIO hog in the board DTS.
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/kstrtox.h>
#include <linux/media-bus-format.h>
#include <linux/mod_devicetable.h>
#include <linux/of.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/string.h>
#include <linux/sysfs.h>

#include <drm/drm_connector.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

#include "../sun4i/sun4i_x8.h"

struct x8_init_cmd {
	u8 cmd;
	u8 len;
	u8 data[8];
};

static const struct x8_init_cmd x8_init_seq[] = {
	{ 0xFF, 5, { 0xFF, 0x98, 0x06, 0x04, 0x01 } },    /*ENEXTC: select Page 1: interface, power, timing and gamma */
	{ 0x08, 1, { 0x10 } },                            /*P1 IFMODE1: Interface Mode Control 1 */
	{ 0x21, 1, { 0x01 } },                            /*P1 DISCTRL2: Display Function Control 2 (EPL=1, DPL=0) */
	{ 0x30, 1, { 0x02 } },                            /*P1 RESCTRL: Resolution Control (480x800) */
	{ 0x31, 1, { 0x02 } },                            /*P1 INVTR: Display Inversion Control (column/N-line) */
	{ 0x40, 1, { 0x16 } },                            /*P1 PWCTRL1: Power Control 1 */
	{ 0x41, 1, { 0x55 } },                            /*P1 PWCTRL2: Power Control 2 */
	{ 0x42, 1, { 0x02 } },                            /*P1 PWCTRL3: Power Control 3 */
	{ 0x43, 1, { 0x09 } },                            /*P1 PWCTRL4: Power Control 4 */
	{ 0x44, 1, { 0x09 } },                            /*P1 PWCTRL5: Power Control 5 */
	{ 0x50, 1, { 0x78 } },                            /*P1 PWCTRL9: Power Control 9 (VREG1 reference) */
	{ 0x51, 1, { 0x78 } },                            /*P1 PWCTRL10: Power Control 10 (VREG2 reference) */
	{ 0x52, 1, { 0x00 } },                            /*P1 VMCTRL1: VCOM Control 1 */
	{ 0x53, 1, { 0x7F } },                            /*P1 VMCTRL2: VCOM Control 2 */
	{ 0x57, 1, { 0x50 } },                            /*P1 vendor control (not named in NDS patch) */
	{ 0x60, 1, { 0x07 } },                            /*P1 SRCTADJ1: Source Timing Adjust 1 */
	{ 0x61, 1, { 0x00 } },                            /*P1 SRCTADJ2: Source Timing Adjust 2 */
	{ 0x62, 1, { 0x08 } },                            /*P1 SRCTADJ3: Source Timing Adjust 3 */
	{ 0x63, 1, { 0x00 } },                            /*P1 SRCTADJ4: Source Timing Adjust 4 */
	{ 0xA0, 1, { 0x00 } },                            /*P1 P_GAMMA(1): Positive Gamma Control 1 */
	{ 0xA1, 1, { 0x08 } },                            /*P1 P_GAMMA(2): Positive Gamma Control 2 */
	{ 0xA2, 1, { 0x11 } },                            /*P1 P_GAMMA(3): Positive Gamma Control 3 */
	{ 0xA3, 1, { 0x0F } },                            /*P1 P_GAMMA(4): Positive Gamma Control 4 */
	{ 0xA4, 1, { 0x09 } },                            /*P1 P_GAMMA(5): Positive Gamma Control 5 */
	{ 0xA5, 1, { 0x1C } },                            /*P1 P_GAMMA(6): Positive Gamma Control 6 */
	{ 0xA6, 1, { 0x0A } },                            /*P1 P_GAMMA(7): Positive Gamma Control 7 */
	{ 0xA7, 1, { 0x0C } },                            /*P1 P_GAMMA(8): Positive Gamma Control 8 */
	{ 0xA8, 1, { 0x00 } },                            /*P1 P_GAMMA(9): Positive Gamma Control 9 */
	{ 0xA9, 1, { 0x05 } },                            /*P1 P_GAMMA(10): Positive Gamma Control 10 */
	{ 0xAA, 1, { 0x04 } },                            /*P1 P_GAMMA(11): Positive Gamma Control 11 */
	{ 0xAB, 1, { 0x00 } },                            /*P1 P_GAMMA(12): Positive Gamma Control 12 */
	{ 0xAC, 1, { 0x0B } },                            /*P1 P_GAMMA(13): Positive Gamma Control 13 */
	{ 0xAD, 1, { 0x31 } },                            /*P1 P_GAMMA(14): Positive Gamma Control 14 */
	{ 0xAE, 1, { 0x2C } },                            /*P1 P_GAMMA(15): Positive Gamma Control 15 */
	{ 0xAF, 1, { 0x00 } },                            /*P1 P_GAMMA(16): Positive Gamma Control 16 */
	{ 0xC0, 1, { 0x00 } },                            /*P1 N_GAMMA(1): Negative Gamma Correction 1 */
	{ 0xC1, 1, { 0x00 } },                            /*P1 N_GAMMA(2): Negative Gamma Correction 2 */
	{ 0xC2, 1, { 0x05 } },                            /*P1 N_GAMMA(3): Negative Gamma Correction 3 */
	{ 0xC3, 1, { 0x0C } },                            /*P1 N_GAMMA(4): Negative Gamma Correction 4 */
	{ 0xC4, 1, { 0x06 } },                            /*P1 N_GAMMA(5): Negative Gamma Correction 5 */
	{ 0xC5, 1, { 0x12 } },                            /*P1 N_GAMMA(6): Negative Gamma Correction 6 */
	{ 0xC6, 1, { 0x09 } },                            /*P1 N_GAMMA(7): Negative Gamma Correction 7 */
	{ 0xC7, 1, { 0x07 } },                            /*P1 N_GAMMA(8): Negative Gamma Correction 8 */
	{ 0xC8, 1, { 0x05 } },                            /*P1 N_GAMMA(9): Negative Gamma Correction 9 */
	{ 0xC9, 1, { 0x09 } },                            /*P1 N_GAMMA(10): Negative Gamma Correction 10 */
	{ 0xCA, 1, { 0x08 } },                            /*P1 N_GAMMA(11): Negative Gamma Correction 11 */
	{ 0xCB, 1, { 0x06 } },                            /*P1 N_GAMMA(12): Negative Gamma Correction 12 */
	{ 0xCC, 1, { 0x0B } },                            /*P1 N_GAMMA(13): Negative Gamma Correction 13 */
	{ 0xCD, 1, { 0x29 } },                            /*P1 N_GAMMA(14): Negative Gamma Correction 14 */
	{ 0xCE, 1, { 0x24 } },                            /*P1 N_GAMMA(15): Negative Gamma Correction 15 */
	{ 0xCF, 1, { 0x00 } },                            /*P1 N_GAMMA(16): Negative Gamma Correction 16 */
	{ 0xFF, 5, { 0xFF, 0x98, 0x06, 0x04, 0x06 } },    /*ENEXTC: select Page 6: vendor GIP mapping/control */
	{ 0x00, 1, { 0x20 } },                            /*P6 STV_A_Rise[10:8] | GIP_0_SET0 */
	{ 0x01, 1, { 0x0A } },                            /*P6 STV_A_Rise[7:0] */
	{ 0x02, 1, { 0x00 } },                            /*P6 GIP_0_SET1 */
	{ 0x03, 1, { 0x00 } },                            /*P6 GIP_0_SET2 */
	{ 0x04, 1, { 0x01 } },                            /*P6 GIP_0_SET3 */
	{ 0x05, 1, { 0x01 } },                            /*P6 GIP_0_SET4 */
	{ 0x06, 1, { 0x98 } },                            /*P6 CLK_A_Rise[10:8] | GIP_0_SET5 */
	{ 0x07, 1, { 0x06 } },                            /*P6 CLK_A_Rise[7:0] */
	{ 0x08, 1, { 0x01 } },                            /*P6 GIP_0_SET6 */
	{ 0x09, 1, { 0x80 } },                            /*P6 GIP_0_SET7 */
	{ 0x0A, 1, { 0x00 } },                            /*P6 GIP_0_SET8 */
	{ 0x0B, 1, { 0x00 } },                            /*P6 GIP_0_SET9 */
	{ 0x0C, 1, { 0x01 } },                            /*P6 GIP_0_SET10 */
	{ 0x0D, 1, { 0x01 } },                            /*P6 GIP_0_SET11 */
	{ 0x0E, 1, { 0x00 } },                            /*P6 GIP_0_SET12 */
	{ 0x0F, 1, { 0x00 } },                            /*P6 GIP_0_SET13 */
	{ 0x10, 1, { 0xF0 } },                            /*P6 GIP_0_SET14 */
	{ 0x11, 1, { 0xF4 } },                            /*P6 GIP_0_SET15 */
	{ 0x12, 1, { 0x01 } },                            /*P6 GIP_0_SET16 */
	{ 0x13, 1, { 0x00 } },                            /*P6 GIP_0_SET17 */
	{ 0x14, 1, { 0x00 } },                            /*P6 GIP_0_SET18 */
	{ 0x15, 1, { 0xC0 } },                            /*P6 GIP_0_SET19 */
	{ 0x16, 1, { 0x08 } },                            /*P6 GIP_0_SET20 */
	{ 0x17, 1, { 0x00 } },                            /*P6 GIP_0_SET21 */
	{ 0x18, 1, { 0x00 } },                            /*P6 GIP_0_SET22 */
	{ 0x19, 1, { 0x00 } },                            /*P6 GIP_0_SET23 */
	{ 0x1A, 1, { 0x00 } },                            /*P6 GIP_0_SET24 */
	{ 0x1B, 1, { 0x00 } },                            /*P6 GIP_0_SET25 */
	{ 0x1C, 1, { 0x00 } },                            /*P6 GIP_0_SET26 */
	{ 0x1D, 1, { 0x00 } },                            /*P6 GIP_0_SET27 */
	{ 0x20, 1, { 0x01 } },                            /*P6 GIP_1_SET0 */
	{ 0x21, 1, { 0x23 } },                            /*P6 GIP_1_SET1 */
	{ 0x22, 1, { 0x45 } },                            /*P6 GIP_1_SET2 */
	{ 0x23, 1, { 0x67 } },                            /*P6 GIP_1_SET3 */
	{ 0x24, 1, { 0x01 } },                            /*P6 GIP_1_SET4 */
	{ 0x25, 1, { 0x23 } },                            /*P6 GIP_1_SET5 */
	{ 0x26, 1, { 0x45 } },                            /*P6 GIP_1_SET6 */
	{ 0x27, 1, { 0x67 } },                            /*P6 GIP_1_SET7 */
	{ 0x30, 1, { 0x11 } },                            /*P6 GIP_2_SET8 */
	{ 0x31, 1, { 0x11 } },                            /*P6 GIP_2_SET9 */
	{ 0x32, 1, { 0x00 } },                            /*P6 GIP_2_SET10 */
	{ 0x33, 1, { 0xEE } },                            /*P6 GIP_2_SET11 */
	{ 0x34, 1, { 0xFF } },                            /*P6 GIP_2_SET12 */
	{ 0x35, 1, { 0xBB } },                            /*P6 GIP_2_SET13 */
	{ 0x36, 1, { 0xAA } },                            /*P6 GIP_2_SET14 */
	{ 0x37, 1, { 0xDD } },                            /*P6 GIP_2_SET15 */
	{ 0x38, 1, { 0xCC } },                            /*P6 GIP_2_SET16 */
	{ 0x39, 1, { 0x66 } },                            /*P6 GIP_2_SET17 */
	{ 0x3A, 1, { 0x77 } },                            /*P6 GIP_2_SET18 */
	{ 0x3B, 1, { 0x22 } },                            /*P6 GIP_2_SET19 */
	{ 0x3C, 1, { 0x22 } },                            /*P6 GIP_2_SET20 */
	{ 0x3D, 1, { 0x22 } },                            /*P6 GIP_2_SET21 */
	{ 0x3E, 1, { 0x22 } },                            /*P6 GIP_2_SET22 */
	{ 0x3F, 1, { 0x22 } },                            /*P6 GIP_2_SET23 */
	{ 0x40, 1, { 0x22 } },                            /*P6 GIP_2_SET24 */
	{ 0x52, 1, { 0x10 } },                            /*P6 undocumented vendor control */
	{ 0x53, 1, { 0x10 } },                            /*P6 GOUT_VGLO Control */
	{ 0xFF, 5, { 0xFF, 0x98, 0x06, 0x04, 0x07 } },    /*ENEXTC: select Page 7: vendor VGL register enable */
	{ 0x17, 1, { 0x22 } },                            /*P7 VGLREGEN: VGL_REG EN */
	{ 0x02, 1, { 0x77 } },                            /*P7 0x02: undocumented vendor register */
	{ 0xE1, 1, { 0x79 } },                            /*P7 0xE1: undocumented vendor register */
	{ 0xFF, 5, { 0xFF, 0x98, 0x06, 0x04, 0x00 } },    /*ENEXTC: select Page 0: standard DCS commands */
	{ 0x3A, 1, { 0x55 } },                            /*COLMOD: DPI/DBI pixel format (0x55=RGB565, 0x66=RGB666; runtime override via colmod) */
	{ 0x36, 1, { 0x03 } },                            /*MADCTL: SS=1, GS=1, BGR=0 (rotation via runtime test T2) */
	{ 0x11, 1, { 0x00 } },                            /*Sleep Out */
	{ 0x29, 1, { 0x00 } },                            /*Display On */
};

struct x8_panel {
	struct drm_panel panel;
	struct device *dev;
	struct gpio_desc *sdo;
	struct gpio_desc *sck;
	struct gpio_desc *csb;
	struct gpio_desc *backlight;
	struct mutex lock;	/* protects register writes vs. sysfs attrs */
	u8 colmod;		/* runtime COLMOD value: 0x55 (RGB565) or 0x66 (RGB666) */
	u8 gamma_idx;		/* index into x8_gamma_profiles */
	bool hw_rotate;		/* expose logical 256x240 mode, rotated by sun4i-drm */
};

/*
 * Page 1 gamma tables (A0..AF positive, C0..CF negative).
 * "x8" is the stock X8 init table; "nds" is the NDS040480800-V3 profile
 * from the upstream Ilitek ILI9806E panel driver.
 */
struct x8_gamma_profile {
	const char *name;
	u8 pos[16];
	u8 neg[16];
};

static const struct x8_gamma_profile x8_gamma_profiles[] = {
	{
		.name = "x8",
		.pos = { 0x00, 0x08, 0x11, 0x0F, 0x09, 0x1C, 0x0A, 0x0C,
			 0x00, 0x05, 0x04, 0x00, 0x0B, 0x31, 0x2C, 0x00 },
		.neg = { 0x00, 0x00, 0x05, 0x0C, 0x06, 0x12, 0x09, 0x07,
			 0x05, 0x09, 0x08, 0x06, 0x0B, 0x29, 0x24, 0x00 },
	},
	{
		.name = "nds",
		.pos = { 0x00, 0x07, 0x0C, 0x0B, 0x03, 0x07, 0x06, 0x04,
			 0x08, 0x0C, 0x13, 0x06, 0x0D, 0x19, 0x10, 0x00 },
		.neg = { 0x00, 0x07, 0x0C, 0x0B, 0x03, 0x07, 0x07, 0x04,
			 0x08, 0x0C, 0x13, 0x06, 0x0D, 0x18, 0x10, 0x00 },
	},
};

static inline struct x8_panel *to_x8_panel(struct drm_panel *panel)
{
	return container_of(panel, struct x8_panel, panel);
}

static void x8_panel_spi_word(struct x8_panel *ctx, bool dc, u8 value)
{
	int bit;

	gpiod_set_value_cansleep(ctx->csb, 0);
	udelay(1);
	gpiod_set_value_cansleep(ctx->sdo, dc);
	udelay(1);
	gpiod_set_value_cansleep(ctx->sck, 1);
	udelay(1);
	gpiod_set_value_cansleep(ctx->sck, 0);
	udelay(1);

	for (bit = 7; bit >= 0; bit--) {
		gpiod_set_value_cansleep(ctx->sdo, (value >> bit) & 1);
		udelay(1);
		gpiod_set_value_cansleep(ctx->sck, 1);
		udelay(1);
		gpiod_set_value_cansleep(ctx->sck, 0);
		udelay(1);
	}

	udelay(1);
	gpiod_set_value_cansleep(ctx->csb, 1);
	udelay(1);
}

static void x8_panel_send_init(struct x8_panel *ctx)
{
	unsigned int i, j;

	for (i = 0; i < ARRAY_SIZE(x8_init_seq); i++) {
		const struct x8_init_cmd *c = &x8_init_seq[i];

		x8_panel_spi_word(ctx, false, c->cmd);
		for (j = 0; j < c->len; j++)
			x8_panel_spi_word(ctx, true, c->data[j]);

		if (c->cmd == 0x11)
			msleep(120);
		else if (c->cmd == 0x29)
			msleep(20);
		else
			usleep_range(1000, 1500);
	}
}

static void x8_panel_select_page(struct x8_panel *ctx, u8 page)
{
	static const u8 prefix[] = { 0xFF, 0x98, 0x06, 0x04 };
	unsigned int i;

	x8_panel_spi_word(ctx, false, 0xFF);
	for (i = 0; i < ARRAY_SIZE(prefix); i++)
		x8_panel_spi_word(ctx, true, prefix[i]);
	x8_panel_spi_word(ctx, true, page);
	usleep_range(1000, 1500);
}

static void x8_panel_set_colmod(struct x8_panel *ctx, u8 value)
{
	/* Make sure we address DCS page 0, then write COLMOD (3Ah). */
	x8_panel_select_page(ctx, 0x00);

	x8_panel_spi_word(ctx, false, 0x3A);
	x8_panel_spi_word(ctx, true, value);
	usleep_range(1000, 1500);
}

static void x8_panel_set_gamma(struct x8_panel *ctx, u8 idx)
{
	const struct x8_gamma_profile *g = &x8_gamma_profiles[idx];
	unsigned int i;

	x8_panel_select_page(ctx, 0x01);

	for (i = 0; i < 16; i++) {
		x8_panel_spi_word(ctx, false, 0xA0 + i);
		x8_panel_spi_word(ctx, true, g->pos[i]);
	}
	for (i = 0; i < 16; i++) {
		x8_panel_spi_word(ctx, false, 0xC0 + i);
		x8_panel_spi_word(ctx, true, g->neg[i]);
	}
	usleep_range(1000, 1500);

	/* Leave the controller on DCS page 0, as after the init sequence. */
	x8_panel_select_page(ctx, 0x00);
}

static ssize_t colmod_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct x8_panel *ctx = dev_get_drvdata(dev);

	return sysfs_emit(buf, "0x%02x\n", ctx->colmod);
}

static ssize_t colmod_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct x8_panel *ctx = dev_get_drvdata(dev);
	unsigned int val;
	int ret;

	ret = kstrtouint(buf, 16, &val);
	if (ret)
		return ret;
	if (val != 0x55 && val != 0x66)
		return -EINVAL;

	mutex_lock(&ctx->lock);
	ctx->colmod = val;
	x8_panel_set_colmod(ctx, val);
	mutex_unlock(&ctx->lock);

	dev_info(ctx->dev, "COLMOD set to 0x%02x\n", val);
	return count;
}
static DEVICE_ATTR_RW(colmod);

static ssize_t gamma_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct x8_panel *ctx = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", x8_gamma_profiles[ctx->gamma_idx].name);
}

static ssize_t gamma_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct x8_panel *ctx = dev_get_drvdata(dev);
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(x8_gamma_profiles); i++) {
		if (sysfs_streq(buf, x8_gamma_profiles[i].name))
			break;
	}
	if (i == ARRAY_SIZE(x8_gamma_profiles))
		return -EINVAL;

	mutex_lock(&ctx->lock);
	ctx->gamma_idx = i;
	x8_panel_set_gamma(ctx, i);
	mutex_unlock(&ctx->lock);

	dev_info(ctx->dev, "gamma profile set to %s\n",
		 x8_gamma_profiles[i].name);
	return count;
}
static DEVICE_ATTR_RW(gamma);

static int x8_panel_prepare(struct drm_panel *panel)
{
	struct x8_panel *ctx = to_x8_panel(panel);

	if (ctx->backlight)
		gpiod_set_value_cansleep(ctx->backlight, 0);
	dev_info(ctx->dev, "sending ILI9806E init sequence\n");
	mutex_lock(&ctx->lock);
	x8_panel_send_init(ctx);
	/* The init table leaves COLMOD at 0x55; apply the runtime choice. */
	if (ctx->colmod != 0x55)
		x8_panel_set_colmod(ctx, ctx->colmod);
	/* The init table carries the x8 gamma; apply another runtime choice. */
	if (ctx->gamma_idx != 0)
		x8_panel_set_gamma(ctx, ctx->gamma_idx);
	mutex_unlock(&ctx->lock);
	dev_info(ctx->dev, "ILI9806E init sequence sent (COLMOD 0x%02x, gamma %s)\n",
		 ctx->colmod, x8_gamma_profiles[ctx->gamma_idx].name);

	return 0;
}

static int x8_panel_enable(struct drm_panel *panel)
{
	struct x8_panel *ctx = to_x8_panel(panel);

	if (ctx->backlight)
		gpiod_set_value_cansleep(ctx->backlight, 1);

	return 0;
}

static int x8_panel_disable(struct drm_panel *panel)
{
	struct x8_panel *ctx = to_x8_panel(panel);

	if (ctx->backlight)
		gpiod_set_value_cansleep(ctx->backlight, 0);

	/* Stop the panel scanout: Display Off (28), then Sleep In (10). */
	mutex_lock(&ctx->lock);
	x8_panel_spi_word(ctx, false, 0x28);
	usleep_range(5000, 6000);	/* >= 5 ms after Display Off */
	x8_panel_spi_word(ctx, false, 0x10);
	mutex_unlock(&ctx->lock);

	return 0;
}

static int x8_panel_unprepare(struct drm_panel *panel)
{
	return 0;
}

static int x8_panel_get_modes(struct drm_panel *panel,
			      struct drm_connector *connector)
{
	static const u32 bus_format = MEDIA_BUS_FMT_RGB666_1X18;
	struct x8_panel *ctx = to_x8_panel(panel);
	struct drm_display_mode *mode;

	mode = drm_mode_create(connector->dev);
	if (!mode)
		return -ENOMEM;

	/*
	 * With x8,hw-rotate the panel still scans the physical 480x800
	 * timing (same totals, sync and pixel clock), but the DRM mode is
	 * the logical 256x240 framebuffer rotated and scaled by sun4i-drm.
	 */
	mode->clock = 33333;
	mode->hdisplay = ctx->hw_rotate ? SUN4I_X8_LOGICAL_W : 480;
	mode->hsync_start = 550;
	mode->hsync_end = 580;
	mode->htotal = 590;
	mode->vdisplay = ctx->hw_rotate ? SUN4I_X8_LOGICAL_H : 800;
	mode->vsync_start = 870;
	mode->vsync_end = 875;
	mode->vtotal = 900;
	mode->type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
	mode->flags = DRM_MODE_FLAG_NHSYNC | DRM_MODE_FLAG_NVSYNC;
	drm_mode_set_name(mode);
	drm_mode_probed_add(connector, mode);

	connector->display_info.bpc = 6;
	connector->display_info.width_mm = 52;
	connector->display_info.height_mm = 87;
	connector->display_info.bus_flags = DRM_BUS_FLAG_DE_HIGH |
					    DRM_BUS_FLAG_PIXDATA_DRIVE_POSEDGE;
	drm_display_info_set_bus_formats(&connector->display_info,
					 &bus_format, 1);

	return 1;
}

static const struct drm_panel_funcs x8_panel_funcs = {
	.prepare = x8_panel_prepare,
	.enable = x8_panel_enable,
	.disable = x8_panel_disable,
	.unprepare = x8_panel_unprepare,
	.get_modes = x8_panel_get_modes,
};

static int x8_panel_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct x8_panel *ctx;
	int ret;

	ctx = devm_kzalloc(dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	ctx->dev = dev;
	mutex_init(&ctx->lock);
	ctx->colmod = 0x55;
	ctx->gamma_idx = 0;
	ctx->hw_rotate = of_property_read_bool(dev->of_node, "x8,hw-rotate");
	ctx->sdo = devm_gpiod_get(dev, "sdo", GPIOD_OUT_LOW);
	if (IS_ERR(ctx->sdo))
		return dev_err_probe(dev, PTR_ERR(ctx->sdo),
				     "Failed to get sdo-gpios\n");
	ctx->sck = devm_gpiod_get(dev, "sck", GPIOD_OUT_LOW);
	if (IS_ERR(ctx->sck))
		return dev_err_probe(dev, PTR_ERR(ctx->sck),
				     "Failed to get sck-gpios\n");
	ctx->csb = devm_gpiod_get(dev, "csb", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->csb))
		return dev_err_probe(dev, PTR_ERR(ctx->csb),
				     "Failed to get csb-gpios\n");
	ctx->backlight = devm_gpiod_get_optional(dev, "backlight", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->backlight))
		return dev_err_probe(dev, PTR_ERR(ctx->backlight),
				     "Failed to get backlight-gpios\n");

	drm_panel_init(&ctx->panel, dev, &x8_panel_funcs,
		       DRM_MODE_CONNECTOR_DPI);
	ctx->panel.prepare_prev_first = true;

	ret = drm_panel_of_backlight(&ctx->panel);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to get backlight\n");

	platform_set_drvdata(pdev, ctx);
	ret = device_create_file(dev, &dev_attr_colmod);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to create colmod sysfs\n");
	ret = device_create_file(dev, &dev_attr_gamma);
	if (ret) {
		device_remove_file(dev, &dev_attr_colmod);
		return dev_err_probe(dev, ret, "Failed to create gamma sysfs\n");
	}

	drm_panel_add(&ctx->panel);

	return 0;
}

static void x8_panel_remove(struct platform_device *pdev)
{
	struct x8_panel *ctx = platform_get_drvdata(pdev);

	device_remove_file(&pdev->dev, &dev_attr_gamma);
	device_remove_file(&pdev->dev, &dev_attr_colmod);
	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id x8_panel_of_match[] = {
	{ .compatible = "x8,ili9806e" },
	{ }
};
MODULE_DEVICE_TABLE(of, x8_panel_of_match);

static struct platform_driver x8_panel_driver = {
	.probe = x8_panel_probe,
	.remove_new = x8_panel_remove,
	.driver = {
		.name = "panel-x8-ili9806e",
		.of_match_table = x8_panel_of_match,
	},
};
module_platform_driver(x8_panel_driver);

MODULE_DESCRIPTION("X8 ILI9806E 480x800 RGB panel driver");
MODULE_LICENSE("GPL");
