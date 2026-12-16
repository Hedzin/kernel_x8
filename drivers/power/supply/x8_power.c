// SPDX-License-Identifier: GPL-2.0-only
/*
 * X8 handheld power/battery support (Allwinner F1C100s).
 *
 * Battery voltage is measured with LRADC channel 0 using the same
 * calibration as the stock power.drv (power_para.adc_exp = 1178).
 * External power (USB) is detected on PA0, active high: measured on X8
 * it is 1 with USB connected and 0 when running from the battery.
 * The power slider is read on PE3 (pulled down, active high = switch OFF;
 * stock key.drv configures the same pin as input and desktop dsk_power
 * polls it).  When OFF is detected the driver requests an orderly poweroff
 * through /sbin/poweroff, which syncs and remounts the root filesystem
 * read-only before requesting RB_POWER_OFF; if the helper cannot be started
 * the kernel falls back to emergency_sync() + kernel_power_off() itself.
 * The unknown power MCU is signalled through PE2: high = keep power on,
 * low = power off (same sequence as stock display.drv/init.axf).
 */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/gpio/consumer.h>
#include <linux/io.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/reboot.h>
#include <linux/workqueue.h>

#define LRADC_CTRL		0x00
#define LRADC_INTC		0x04
#define LRADC_INTS		0x08
#define LRADC_DATA0		0x0c

#define LRADC_CTRL_ENABLE	BIT(0)
#define LRADC_INTS_DATA0	BIT(0)

#define X8_DEFAULT_ADC_EXP	1178
#define X8_POLL_MS		2000
#define X8_SAMPLE_COUNT		7

#define X8_SWITCH_POLL_MS	100
#define X8_SWITCH_DEBOUNCE	2

/* suniv PIO: banks are 0x24 bytes apart; PE PULL0 = 4*0x24 + 0x1c */
#define X8_PIO_PE_PULL0		0xac
#define X8_PE3_PULL_SHIFT	6

struct x8_power {
	struct device *dev;
	void __iomem *lradc;
	void __iomem *pio;
	struct gpio_desc *ext_power_gpio;
	struct gpio_desc *mcu_pwr_gpio;
	struct gpio_desc *power_switch_gpio;
	u32 adc_exp;
	struct mutex lock;
	struct power_supply *psy;
	struct delayed_work work;
	struct delayed_work sw_work;
	int switch_off_count;

	int voltage_mv;
	int capacity;
	int status;
	bool present;
	int last_voltage_mv;
	int last_status;
	int last_capacity;
};

static int x8_lradc_read(struct x8_power *p)
{
	int i;

	writel(LRADC_INTS_DATA0, p->lradc + LRADC_INTS);
	for (i = 0; i < 50; i++) {
		if (readl(p->lradc + LRADC_INTS) & LRADC_INTS_DATA0)
			return readl(p->lradc + LRADC_DATA0) & 0x3f;
		usleep_range(1000, 2000);
	}
	return -ETIMEDOUT;
}

static void x8_power_update(struct x8_power *p)
{
	int i, ret, sum = 0, count = 0, avg, mv;
	bool ext_power, full = false;
	int level;

	for (i = 0; i < X8_SAMPLE_COUNT; i++) {
		ret = x8_lradc_read(p);
		if (ret >= 0) {
			sum += ret;
			count++;
		}
		usleep_range(2000, 3000);
	}
	if (!count) {
		dev_dbg(p->dev, "LRADC sample timeout\n");
		return;
	}
	avg = sum / count;

	/*
	 * Stock formula: floor(avg * 2000 / 63) * adc_exp * 0.0025 mV.
	 * With adc_exp = 1178 this is ~93 mV per LRADC step.
	 */
	mv = ((avg * 2000 / 63) * p->adc_exp) / 400;

	ext_power = gpiod_get_value_cansleep(p->ext_power_gpio) > 0;

	if (ext_power) {
		/* Stock power.drv thresholds with PA0=1 (USB power present). */
		if (mv > 3800) {
			level = 5;
			full = true;
		} else if (mv >= 3701) {
			level = 4;
		} else if (mv >= 3601) {
			level = 3;
		} else if (mv >= 3201) {
			level = 2;
		} else if (mv >= 3001) {
			level = 1;
		} else {
			level = 0;
		}
	} else {
		/* Stock power.drv thresholds with PA0=0 (running on battery). */
		if (mv > 3550) {
			level = 5;
			full = true;
		} else if (mv >= 3401) {
			level = 4;
		} else if (mv >= 3301) {
			level = 3;
		} else if (mv >= 3201) {
			level = 2;
		} else if (mv >= 3001) {
			level = 1;
		} else {
			level = 0;
		}
	}

	p->present = true;
	p->voltage_mv = mv;
	p->capacity = level * 20;
	if (ext_power)
		p->status = full ? POWER_SUPPLY_STATUS_FULL :
				    POWER_SUPPLY_STATUS_CHARGING;
	else
		p->status = POWER_SUPPLY_STATUS_DISCHARGING;

	if (p->voltage_mv != p->last_voltage_mv ||
	    p->status != p->last_status) {
		dev_info(p->dev,
			 "battery: avg=%d voltage=%d mV capacity=%d%% status=%d ext_power=%d\n",
			 avg, p->voltage_mv, p->capacity, p->status, ext_power);
		p->last_voltage_mv = p->voltage_mv;
		p->last_status = p->status;
	}
}

static void x8_power_work(struct work_struct *work)
{
	struct x8_power *p = container_of(work, struct x8_power, work.work);

	mutex_lock(&p->lock);
	x8_power_update(p);
	mutex_unlock(&p->lock);

	power_supply_changed(p->psy);
	schedule_delayed_work(&p->work, msecs_to_jiffies(X8_POLL_MS));
}

static int x8_power_off(struct sys_off_data *data)
{
	struct x8_power *p = data->cb_data;
	int i;

	dev_info(p->dev, "power off: driving MCU power line low\n");
	gpiod_set_value_cansleep(p->mcu_pwr_gpio, 0);

	/* Stock firmware loops until the MCU cuts power; wait for it. */
	for (i = 0; i < 20; i++)
		msleep(100);

	dev_err(p->dev, "power off: MCU did not cut power within 2s\n");
	return NOTIFY_DONE;
}

static void x8_switch_work(struct work_struct *work)
{
	struct x8_power *p = container_of(to_delayed_work(work),
					  struct x8_power, sw_work);
	int off;

	off = gpiod_get_value_cansleep(p->power_switch_gpio) > 0;
	if (off) {
		if (++p->switch_off_count >= X8_SWITCH_DEBOUNCE) {
			dev_info(p->dev,
				 "power switch OFF detected, requesting orderly poweroff\n");
			orderly_poweroff(true);
			return;
		}
	} else {
		p->switch_off_count = 0;
	}

	schedule_delayed_work(&p->sw_work,
			      msecs_to_jiffies(X8_SWITCH_POLL_MS));
}

static enum power_supply_property x8_power_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
};

static int x8_power_get_property(struct power_supply *psy,
				 enum power_supply_property psp,
				 union power_supply_propval *val)
{
	struct x8_power *p = power_supply_get_drvdata(psy);

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = p->status;
		break;
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = p->present;
		break;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LION;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = p->voltage_mv * 1000;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		val->intval = p->capacity;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
		val->intval = 2200000;	/* 2200 mAh from boot1 [power] */
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static const struct power_supply_desc x8_power_desc = {
	.name = "miyoo-battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = x8_power_props,
	.num_properties = ARRAY_SIZE(x8_power_props),
	.get_property = x8_power_get_property,
};

static int x8_power_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct power_supply_config psy_cfg = {};
	struct x8_power *p;
	u32 ctrl;
	int ret;

	p = devm_kzalloc(dev, sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	p->dev = dev;
	mutex_init(&p->lock);

	p->lradc = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(p->lradc))
		return dev_err_probe(dev, PTR_ERR(p->lradc), "failed to map LRADC\n");

	p->pio = devm_ioremap(dev, 0x01c20800, 0x400);
	if (!p->pio)
		return dev_err_probe(dev, -ENOMEM, "failed to map PIO\n");

	ret = device_property_read_u32(dev, "x8,adc-exp", &p->adc_exp);
	if (ret)
		p->adc_exp = X8_DEFAULT_ADC_EXP;

	/* Keep the MCU power latch asserted while Linux is running. */
	p->mcu_pwr_gpio = devm_gpiod_get(dev, "mcu-power", GPIOD_OUT_HIGH);
	if (IS_ERR(p->mcu_pwr_gpio))
		return dev_err_probe(dev, PTR_ERR(p->mcu_pwr_gpio),
				     "failed to get MCU power GPIO\n");

	p->ext_power_gpio = devm_gpiod_get(dev, "ext-power", GPIOD_IN);
	if (IS_ERR(p->ext_power_gpio))
		return dev_err_probe(dev, PTR_ERR(p->ext_power_gpio),
				     "failed to get external power GPIO\n");

	p->power_switch_gpio = devm_gpiod_get(dev, "power-switch", GPIOD_IN);
	if (IS_ERR(p->power_switch_gpio))
		return dev_err_probe(dev, PTR_ERR(p->power_switch_gpio),
				     "failed to get power switch GPIO\n");

	/*
	 * PE3 needs a pull-down (stock key.drv uses pull-down too): the
	 * switch circuit drives it high only in the OFF position.
	 */
	{
		u32 v = readl(p->pio + X8_PIO_PE_PULL0);

		v = (v & ~(3u << X8_PE3_PULL_SHIFT)) |
		    (2u << X8_PE3_PULL_SHIFT);
		writel(v, p->pio + X8_PIO_PE_PULL0);
	}

	/* LRADC channel 0: continuous conversion, data-ready polling. */
	ctrl = readl(p->lradc + LRADC_CTRL);
	writel(ctrl | LRADC_CTRL_ENABLE, p->lradc + LRADC_CTRL);
	writel(0, p->lradc + LRADC_INTC);
	writel(readl(p->lradc + LRADC_INTS), p->lradc + LRADC_INTS);
	p->last_voltage_mv = -1;
	p->last_status = -1;

	mutex_lock(&p->lock);
	x8_power_update(p);
	mutex_unlock(&p->lock);

	psy_cfg.drv_data = p;
	p->psy = devm_power_supply_register(dev, &x8_power_desc, &psy_cfg);
	if (IS_ERR(p->psy))
		return dev_err_probe(dev, PTR_ERR(p->psy),
				     "failed to register battery\n");

	ret = devm_register_sys_off_handler(dev, SYS_OFF_MODE_POWER_OFF,
					    SYS_OFF_PRIO_DEFAULT,
					    x8_power_off, p);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to register poweroff handler\n");

	INIT_DELAYED_WORK(&p->work, x8_power_work);
	INIT_DELAYED_WORK(&p->sw_work, x8_switch_work);
	schedule_delayed_work(&p->work, msecs_to_jiffies(X8_POLL_MS));
	schedule_delayed_work(&p->sw_work,
			      msecs_to_jiffies(X8_SWITCH_POLL_MS));

	dev_info(dev, "X8 power ready: %d mV, %d%%, status %d\n",
		 p->voltage_mv, p->capacity, p->status);
	return 0;
}

static void x8_power_remove(struct platform_device *pdev)
{
	struct x8_power *p = platform_get_drvdata(pdev);

	cancel_delayed_work_sync(&p->work);
	cancel_delayed_work_sync(&p->sw_work);
}

static const struct of_device_id x8_power_of_match[] = {
	{ .compatible = "x8,x8-power" },
	{ },
};
MODULE_DEVICE_TABLE(of, x8_power_of_match);

static struct platform_driver x8_power_driver = {
	.driver = {
		.name = "x8-power",
		.of_match_table = x8_power_of_match,
	},
	.probe = x8_power_probe,
	.remove = x8_power_remove,
};
module_platform_driver(x8_power_driver);

MODULE_DESCRIPTION("X8 handheld battery/charger/poweroff driver");
MODULE_LICENSE("GPL");
