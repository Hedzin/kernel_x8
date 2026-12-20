// SPDX-License-Identifier: GPL-2.0
/*
 * X8 handheld console input driver.
 *
 * MiyooCFW-style monolithic polled keypad: a 2x4 GPIO key matrix plus an
 * analog resistor-ladder keypad read through the F1C100s TP ADC.  A timer
 * scans both sources, debounces them and reports standard Linux input events.
 *
 * The two "sticks" are digital 8-way switches wired in parallel with matrix
 * columns: the left stick drives PE4+PA2 (D-pad contacts) and the right stick
 * drives PF5+PE5 (X/Y/A/B contacts).  Scanning the full matrix mask makes
 * diagonals arrive as simultaneous standard key presses, which matches the
 * MiyooCFW approach where built-in sticks duplicate digital buttons.
 */
#include <linux/delay.h>
#include <linux/gpio.h>
#include <linux/input.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mod_devicetable.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/timer.h>
#if IS_ENABLED(CONFIG_X8_MIYOO_COMPAT)
#include <linux/x8_miyoo_compat.h>
#endif

#define X8_POLL_MS		20
#define X8_DEBOUNCE		2

/* TP (touch panel / ADC) registers, base 0x01c24800 */
#define X8_TP_CTRL0		0x00
#define X8_TP_CTRL1		0x04
#define X8_TP_FIFOC		0x10
#define X8_TP_FIFOS		0x14
#define X8_TP_DATA		0x24

#define X8_TP_FIFO_PENDING	BIT(16)

/* suniv GPIO numbers on a single 192-line gpiochip (banks A..F) */
#define X8_GPIO_PF(n)		(5 * 32 + (n))
#define X8_GPIO_PE(n)		(4 * 32 + (n))
#define X8_GPIO_PA(n)		(0 * 32 + (n))

static const int x8_row_gpios[2] = {
	X8_GPIO_PF(0), X8_GPIO_PF(4),
};

/* ksin0..ksin3: PF5, PE5, PE4, PA2 */
static const int x8_col_gpios[4] = {
	X8_GPIO_PF(5), X8_GPIO_PE(5), X8_GPIO_PE(4), X8_GPIO_PA(2),
};

/*
 * Matrix layout confirmed on hardware 2026-12-15 (evdev + driver debug):
 * row 0 = PF0 high / PF4 low, row 1 = PF4 high / PF0 low; columns 0..3 are
 * PF5, PE5, PE4, PA2 and read active high.
 */
static const unsigned short x8_matrix_keymap[2][4] = {
	{ KEY_LEFTSHIFT, KEY_SPACE, KEY_UP, KEY_LEFT },
	{ KEY_LEFTCTRL, KEY_LEFTALT, KEY_DOWN, KEY_RIGHT },
};

/*
 * ADC ladder bands decoded from ePOS key.drv 0x1b10 (value after >>1),
 * confirmed on hardware 2026-12-15:
 * band0..8 = R1, R2, L2, L1, SELECT, MENU, START, VOL+, VOL-.
 */
#define X8_ADC_BANDS		9
#define X8_ADC_RESET_BAND	5	/* MENU/RESET -> KEY_RIGHTCTRL */
static const unsigned short x8_adc_keymap[X8_ADC_BANDS] = {
	KEY_BACKSPACE, KEY_PAGEDOWN, KEY_PAGEUP, KEY_TAB, KEY_ESC,
	KEY_RIGHTCTRL, KEY_ENTER, KEY_VOLUMEUP, KEY_VOLUMEDOWN,
};

struct x8_debounce {
	int raw;
	int count;
	int stable;
};

struct x8_input {
	struct input_dev *input;
	struct timer_list timer;
	void __iomem *tp;
	void __iomem *pio;
	struct x8_debounce mat_db;
	struct x8_debounce adc_db;
	u32 adc_raw;
	int mat_active;		/* debounced bitmask, 8 bits = 2x4 matrix */
	int adc_active;
	int out_mat;		/* matrix keys currently reported to evdev */
	int out_adc;		/* ADC key band currently reported, -1 if none */
	int reset_was_down;
	int reset_hotkey_ok;	/* RESET was pressed before any other key */
	int reset_hotkey_seen;	/* a RESET+key combo fired during this press */
	int reset_tap;		/* 1 = report RESET press, 2 = report release */
};

/* MiyooCFW hotkey index for RESET + matrix key (x:a:y:b:up:down:left:right:select:start:l2:r2) */
static unsigned int x8_hotkey_index(int m)
{
	if (m & BIT(0))
		return 1;	/* X (KEY_LEFTSHIFT) */
	if (m & BIT(5))
		return 2;	/* A (KEY_LEFTALT) */
	if (m & BIT(1))
		return 3;	/* Y (KEY_SPACE) */
	if (m & BIT(4))
		return 4;	/* B (KEY_LEFTCTRL) */
	if (m & BIT(2))
		return 5;	/* UP */
	if (m & BIT(6))
		return 6;	/* DOWN */
	if (m & BIT(3))
		return 7;	/* LEFT */
	if (m & BIT(7))
		return 8;	/* RIGHT */
	return 0;
}

static int x8_debounce(struct x8_debounce *d, int raw)
{
	if (raw == d->raw) {
		if (d->count < X8_DEBOUNCE)
			d->count++;
	} else {
		d->raw = raw;
		d->count = 1;
	}
	if (d->count >= X8_DEBOUNCE)
		d->stable = raw;
	return d->stable;
}

static u32 x8_matrix_scan(void)
{
	u32 mask = 0;
	int row, col;

	for (row = 0; row < 2; row++) {
		gpio_set_value(x8_row_gpios[0], row == 0);
		gpio_set_value(x8_row_gpios[1], row == 1);
		udelay(5);
		for (col = 0; col < 4; col++)
			if (gpio_get_value(x8_col_gpios[col]))
				mask |= BIT(row * 4 + col);
	}
	return mask;
}

static void x8_tp_init(struct x8_input *p)
{
	u32 c0, c1, fc;

	c1 = readl(p->tp + X8_TP_CTRL1);
	writel((c1 | 0x30) & ~0xf, p->tp + X8_TP_CTRL1);

	c0 = readl(p->tp + X8_TP_CTRL0);
	c0 = (c0 | 0x0f000000 | 0x00800000 | 0x00300000 | 0x7f) &
	     ~0x00400000;
	writel(c0, p->tp + X8_TP_CTRL0);

	fc = readl(p->tp + X8_TP_FIFOC);
	fc |= BIT(16);			/* DATA_IRQ_EN: run conversions */
	writel(fc, p->tp + X8_TP_FIFOC);
	fc = (readl(p->tp + X8_TP_FIFOC) & ~0x1f00) | (7 << 8);
	writel(fc, p->tp + X8_TP_FIFOC);

	c0 = (readl(p->tp + X8_TP_CTRL0) & ~0x000f0000) | (9 << 16);
	writel(c0, p->tp + X8_TP_CTRL0);

	/* TP_ADC_SELECT=1, ADC_CHAN_SELECT=0: the PA3/TPY2 ladder */
	writel((readl(p->tp + X8_TP_CTRL1) & ~0xf) | 8, p->tp + X8_TP_CTRL1);

	/* Drop stale FIFO contents, clear pending status. */
	writel(readl(p->tp + X8_TP_FIFOC) | (8 << 4), p->tp + X8_TP_FIFOC);
	writel(readl(p->tp + X8_TP_FIFOS), p->tp + X8_TP_FIFOS);
}

static u32 x8_tp_read_avg(struct x8_input *p)
{
	u32 st = readl(p->tp + X8_TP_FIFOS);
	u32 sum = 0;
	int i;

	if (st & X8_TP_FIFO_PENDING) {
		for (i = 0; i < 8; i++)
			sum += readl(p->tp + X8_TP_DATA) & 0xfff;
		writel(st, p->tp + X8_TP_FIFOS);
		writel(readl(p->tp + X8_TP_FIFOC) | (1 << 4),
		       p->tp + X8_TP_FIFOC);
		p->adc_raw = sum >> 3;
	}
	return p->adc_raw >> 1;
}

static int x8_adc_decode(int v)
{
	if (v > 1600)
		return -1;
	if (v < 180)
		return 0;
	if (v > 210 && v < 320)
		return 1;
	if (v > 350 && v < 450)
		return 2;
	if (v > 480 && v < 570)
		return 3;
	if (v > 600 && v < 700)
		return 4;
	if (v > 750 && v < 850)
		return 5;
	if (v > 900 && v < 1000)
		return 6;
	if (v > 1030 && v < 1150)
		return 7;
	if (v > 1180 && v < 1280)
		return 8;
	return -1;
}

static void x8_report_key(struct x8_input *p, unsigned int code, bool press)
{
	if (code)
		input_report_key(p->input, code, press);
}

/* Enable the weak pull-ups the stock firmware configures on all matrix lines
 * (sunxi PIO: banks are 0x24 bytes apart, PULL0 at +0x1c, 2 bits per pin). */
static void x8_matrix_pulls(struct x8_input *p)
{
	u32 off, v;

	/* PF5 (col0) */
	off = 5 * 0x24 + 0x1c;
	v = readl(p->pio + off);
	v = (v & ~(3u << 10)) | (1u << 10);
	writel(v, p->pio + off);

	/* PE4 (col2), PE5 (col1) */
	off = 4 * 0x24 + 0x1c;
	v = readl(p->pio + off);
	v = (v & ~(0xfu << 8)) | (1u << 8) | (1u << 10);
	writel(v, p->pio + off);

	/* PA2 (col3) */
	off = 0 * 0x24 + 0x1c;
	v = readl(p->pio + off);
	v = (v & ~(3u << 4)) | (1u << 4);
	writel(v, p->pio + off);
}

static void x8_poll(struct timer_list *t)
{
	struct x8_input *p = from_timer(p, t, timer);
	int mraw, m, araw, a, v = -1, i;
	bool adc_changed, reset_now, reset_prev, changed = false;
	int want_mat, want_adc;

	mraw = (int)x8_matrix_scan();
	m = x8_debounce(&p->mat_db, mraw);

	/* Always scan the ADC ladder: RESET/MENU+matrix hotkey combos press
	 * both a matrix key and an ADC key at the same time. */
	v = x8_tp_read_avg(p);
	araw = x8_adc_decode(v);
	/* ePOS keeps the pressed ladder key through dead bands */
	if (araw < 0 && p->adc_active >= 0 && v <= 1600)
		araw = p->adc_active;
	a = x8_debounce(&p->adc_db, araw);

	adc_changed = a != p->adc_active;
	if (adc_changed) {
		if (a >= 0) {
#if IS_ENABLED(CONFIG_X8_MIYOO_COMPAT)
			if (x8_adc_keymap[a] == KEY_VOLUMEUP)
				x8_miyoo_volume_step(1);
			else if (x8_adc_keymap[a] == KEY_VOLUMEDOWN)
				x8_miyoo_volume_step(-1);
#endif
		}
		p->adc_active = a;
	}
	p->mat_active = m;

	reset_now = (a == X8_ADC_RESET_BAND);
	reset_prev = p->reset_was_down;
	p->reset_was_down = reset_now;
	if (reset_now && !reset_prev) {
		p->reset_hotkey_ok = (m == 0);
		p->reset_hotkey_seen = 0;
	}
	if (!reset_now && reset_prev) {
		if (p->reset_hotkey_ok && !p->reset_hotkey_seen &&
		    !p->reset_tap)
			p->reset_tap = 1;
		p->reset_hotkey_ok = 0;
		p->reset_hotkey_seen = 0;
	}

	want_mat = m;
	want_adc = a;
	if (reset_now) {
		want_adc = -1;
		if (p->reset_hotkey_ok) {
			unsigned int idx = x8_hotkey_index(m);

			if (idx) {
				p->reset_hotkey_seen = 1;
#if IS_ENABLED(CONFIG_X8_MIYOO_COMPAT)
				x8_miyoo_hotkey_report(idx);
#endif
			}
			want_mat = p->out_mat;
		}
	}

	if (want_mat != p->out_mat) {
		for (i = 0; i < 8; i++) {
			if ((want_mat ^ p->out_mat) & BIT(i)) {
				x8_report_key(p, x8_matrix_keymap[i / 4][i % 4],
					      (want_mat & BIT(i)) != 0);
			}
		}
		p->out_mat = want_mat;
		changed = true;
	}
	if (want_adc != p->out_adc) {
		if (p->out_adc >= 0)
			x8_report_key(p, x8_adc_keymap[p->out_adc], false);
		if (want_adc >= 0)
			x8_report_key(p, x8_adc_keymap[want_adc], true);
		p->out_adc = want_adc;
		changed = true;
	}
	if (p->reset_tap == 1) {
		x8_report_key(p, KEY_RIGHTCTRL, true);
		p->reset_tap = 2;
		changed = true;
	} else if (p->reset_tap == 2) {
		x8_report_key(p, KEY_RIGHTCTRL, false);
		p->reset_tap = 0;
		changed = true;
	}
	if (changed)
		input_sync(p->input);

	mod_timer(&p->timer, jiffies + msecs_to_jiffies(X8_POLL_MS));
}

static int x8_input_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct x8_input *p;
	struct input_dev *input;
	int i, ret, key;
	int rows_req = 0, cols_req = 0;

	p = devm_kzalloc(dev, sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;

	p->tp = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(p->tp))
		return PTR_ERR(p->tp);

	p->pio = devm_ioremap(dev, 0x01c20800, 0x400);
	if (!p->pio)
		return -ENOMEM;

	p->mat_db.raw = -1;
	p->mat_db.stable = -1;
	p->adc_db.raw = -1;
	p->adc_db.stable = -1;
	p->mat_active = 0;
	p->adc_active = -1;
	p->out_mat = 0;
	p->out_adc = -1;
	p->adc_raw = 0xffff;

	for (i = 0; i < 2; i++) {
		ret = gpio_request(x8_row_gpios[i], "x8-matrix");
		if (ret)
			goto err_gpio;
		rows_req++;
		ret = gpio_direction_output(x8_row_gpios[i], 0);
		if (ret)
			goto err_gpio;
	}
	for (i = 0; i < 4; i++) {
		ret = gpio_request(x8_col_gpios[i], "x8-matrix");
		if (ret)
			goto err_gpio;
		cols_req++;
		ret = gpio_direction_input(x8_col_gpios[i]);
		if (ret)
			goto err_gpio;
	}
	x8_matrix_pulls(p);

	input = devm_input_allocate_device(dev);
	if (!input) {
		ret = -ENOMEM;
		goto err_gpio;
	}
	p->input = input;
	input->name = "x8-input";
	input->phys = "x8-input/input0";
	input->id.bustype = BUS_HOST;

	for (key = 0; key < 2; key++) {
		for (i = 0; i < 4; i++)
			input_set_capability(input, EV_KEY,
					     x8_matrix_keymap[key][i]);
	}
	for (i = 0; i < X8_ADC_BANDS; i++)
		input_set_capability(input, EV_KEY, x8_adc_keymap[i]);

	/* Bring up the ADC before the timer starts producing samples. */
	x8_tp_init(p);

	ret = input_register_device(input);
	if (ret)
		goto err_gpio;

	timer_setup(&p->timer, x8_poll, 0);
	platform_set_drvdata(pdev, p);
	mod_timer(&p->timer, jiffies + msecs_to_jiffies(X8_POLL_MS));

	dev_info(dev,
		 "X8 input ready (matrix 2x4 full mask, 2 digital 8-way sticks + TP ADC ladder)\n");
	return 0;

err_gpio:
	for (i = 0; i < rows_req; i++)
		gpio_free(x8_row_gpios[i]);
	for (i = 0; i < cols_req; i++)
		gpio_free(x8_col_gpios[i]);
	return ret;
}

static void x8_input_remove(struct platform_device *pdev)
{
	struct x8_input *p = platform_get_drvdata(pdev);
	int i;

	timer_shutdown_sync(&p->timer);
	for (i = 0; i < 2; i++)
		gpio_free(x8_row_gpios[i]);
	for (i = 0; i < 4; i++)
		gpio_free(x8_col_gpios[i]);
}

static const struct of_device_id x8_input_of_match[] = {
	{ .compatible = "x8,x8-input" },
	{ }
};
MODULE_DEVICE_TABLE(of, x8_input_of_match);

static struct platform_driver x8_input_driver = {
	.driver = {
		.name = "x8-input",
		.of_match_table = x8_input_of_match,
	},
	.probe = x8_input_probe,
	.remove = x8_input_remove,
};
module_platform_driver(x8_input_driver);

MODULE_DESCRIPTION("X8 matrix + ADC keypad input driver");
MODULE_LICENSE("GPL");
