// SPDX-License-Identifier: GPL-2.0-only
/*
 * leds-it8613e.c - LED class driver for ITE IT8613E SuperIO GPLED1/GPLED2
 */

#define DRVNAME "leds-it8613e"
#define pr_fmt(fmt) DRVNAME ": " fmt

#include <linux/dmi.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/kernel.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/pm.h>

/* SuperIO PnP registers */
#define SIO_REG_CTRL		0x02
#define SIO_REG_LDN		0x07
#define SIO_REG_DEVID_HI	0x20
#define SIO_REG_DEVID_LO	0x21

#define IT8613E_CHIP_ID		0x8613
#define IT8613E_LDN_GPIO	0x07

/* LDN 0x07 GPLED1 / GPLED2 mapping and control registers */
#define IT8613E_REG_GPLED1_MAP	0xF8
#define IT8613E_REG_GPLED1_CTRL	0xF9
#define IT8613E_REG_GPLED2_MAP	0xFA
#define IT8613E_REG_GPLED2_CTRL	0xFB

/* GPLED control bits (0xF9 / 0xFB) */
#define GPLED_CTRL_FORCE_LOW	0x01	/* Force pin LOW (LED OFF) */
#define GPLED_CTRL_FREQ_4HZ	0x00	/* 250 ms period */
#define GPLED_CTRL_FREQ_1HZ	0x02	/* 1000 ms period */
#define GPLED_CTRL_FREQ_025HZ	0x04	/* 4000 ms period */
#define GPLED_CTRL_FREQ_0125HZ	0x06	/* 8000 ms period */

static unsigned short sio_port;
module_param(sio_port, ushort, 0444);
MODULE_PARM_DESC(sio_port, "SuperIO I/O port base (0x2e or 0x4e; default: auto-probe)");

static unsigned int gpled = 2;
module_param(gpled, uint, 0444);
MODULE_PARM_DESC(gpled, "IT8613E GPLED channel (1 = 0xF8/0xF9, 2 = 0xFA/0xFB; default: 2)");

static unsigned int gpio_pin = 0x20;
module_param(gpio_pin, uint, 0444);
MODULE_PARM_DESC(gpio_pin, "GPIO pin mapping value (0x01..0x3f; default: 0x20 = GP50 on TianBei/Aoostar N1 Pro)");

static bool sleep_off = true;
module_param(sleep_off, bool, 0644);
MODULE_PARM_DESC(sleep_off, "Turn LED completely OFF during suspend/s2idle (default: true)");

static bool force;
module_param(force, bool, 0444);
MODULE_PARM_DESC(force, "Skip DMI board check and force loading on any IT8613E board (default: false)");

static unsigned short force_id;
module_param(force_id, ushort, 0444);
MODULE_PARM_DESC(force_id, "Override expected ITE chip ID (default: 0, expects 0x8613)");

struct it8613e_led_data {
	struct led_classdev cdev;
	struct mutex lock;
	unsigned short base;
	u8 reg_map;
	u8 reg_ctrl;
	u8 pin_val;
	/* Initial hardware state read at probe, restored on cleanup */
	u8 init_map;
	u8 init_ctrl;
	/* Shadow state for restore on resume */
	u8 saved_map;
	u8 saved_ctrl;
	bool suspended;
};

static struct platform_device *it8613e_pdev;

static inline void superio_outb(unsigned short base, u8 reg, u8 val)
{
	outb(reg, base);
	outb(val, base + 1);
}

static inline u8 superio_inb(unsigned short base, u8 reg)
{
	outb(reg, base);
	return inb(base + 1);
}

static int superio_enter(unsigned short base)
{
	if (!request_muxed_region(base, 2, DRVNAME))
		return -EBUSY;

	outb(0x87, base);
	outb(0x01, base);
	outb(0x55, base);
	outb(base == 0x2e ? 0x55 : 0xaa, base);
	return 0;
}

static void superio_exit(unsigned short base, bool send_exit)
{
	if (send_exit)
		superio_outb(base, SIO_REG_CTRL, 0x02);
	release_region(base, 2);
}

static int it8613e_read_gpled(struct it8613e_led_data *data, u8 *map_val, u8 *ctrl_val)
{
	int err;

	err = superio_enter(data->base);
	if (err)
		return err;

	superio_outb(data->base, SIO_REG_LDN, IT8613E_LDN_GPIO);
	*map_val = superio_inb(data->base, data->reg_map);
	*ctrl_val = superio_inb(data->base, data->reg_ctrl);
	superio_exit(data->base, true);
	return 0;
}

static int it8613e_write_gpled(struct it8613e_led_data *data, u8 map_val, u8 ctrl_val)
{
	int err;

	err = superio_enter(data->base);
	if (err)
		return err;

	superio_outb(data->base, SIO_REG_LDN, IT8613E_LDN_GPIO);
	if (map_val) {
		/* Write control before mapping to avoid a brief 4 Hz blink glitch */
		superio_outb(data->base, data->reg_ctrl, ctrl_val);
		superio_outb(data->base, data->reg_map, map_val);
	} else {
		/* Unmap pin before clearing control to avoid a brief 4 Hz blink glitch */
		superio_outb(data->base, data->reg_map, map_val);
		superio_outb(data->base, data->reg_ctrl, ctrl_val);
	}
	superio_exit(data->base, true);
	return 0;
}

static int it8613e_led_brightness_set(struct led_classdev *cdev,
				      enum led_brightness brightness)
{
	struct it8613e_led_data *data = container_of(cdev, struct it8613e_led_data, cdev);
	u8 map_val, ctrl_val;
	int err = 0;

	if (brightness == LED_OFF) {
		map_val = data->pin_val;
		ctrl_val = GPLED_CTRL_FORCE_LOW;
	} else {
		/* Disabling GPLED mapping returns pin to solid-ON power state */
		map_val = 0x00;
		ctrl_val = 0x00;
	}

	mutex_lock(&data->lock);
	if (data->suspended) {
		data->saved_map = map_val;
		data->saved_ctrl = ctrl_val;
	} else {
		err = it8613e_write_gpled(data, map_val, ctrl_val);
		if (!err) {
			data->saved_map = map_val;
			data->saved_ctrl = ctrl_val;
		}
	}
	mutex_unlock(&data->lock);
	return err;
}

static int it8613e_led_blink_set(struct led_classdev *cdev,
				 unsigned long *delay_on,
				 unsigned long *delay_off)
{
	struct it8613e_led_data *data = container_of(cdev, struct it8613e_led_data, cdev);
	u8 ctrl_val;
	int err = 0;

	might_sleep();

	/* Default to 1 Hz if caller passes 0/0 */
	if (*delay_on == 0 && *delay_off == 0) {
		*delay_on = 500;
		*delay_off = 500;
	}

	/* Hardware blink only supports 50% duty cycle */
	if (*delay_on != *delay_off)
		return -EINVAL;

	if (*delay_on <= 200) {
		ctrl_val = GPLED_CTRL_FREQ_4HZ;
		*delay_on = 125;
		*delay_off = 125;
	} else if (*delay_on <= 1000) {
		ctrl_val = GPLED_CTRL_FREQ_1HZ;
		*delay_on = 500;
		*delay_off = 500;
	} else if (*delay_on <= 3000) {
		ctrl_val = GPLED_CTRL_FREQ_025HZ;
		*delay_on = 2000;
		*delay_off = 2000;
	} else if (*delay_on <= 6000) {
		ctrl_val = GPLED_CTRL_FREQ_0125HZ;
		*delay_on = 4000;
		*delay_off = 4000;
	} else {
		return -EINVAL;
	}

	mutex_lock(&data->lock);
	if (data->suspended) {
		data->saved_map = data->pin_val;
		data->saved_ctrl = ctrl_val;
	} else {
		err = it8613e_write_gpled(data, data->pin_val, ctrl_val);
		if (!err) {
			data->saved_map = data->pin_val;
			data->saved_ctrl = ctrl_val;
		}
	}
	mutex_unlock(&data->lock);
	return err;
}

static void it8613e_led_cleanup(void *arg)
{
	struct it8613e_led_data *data = arg;

	/*
	 * Registered BEFORE devm_led_classdev_register(), so LIFO unwinding
	 * unregisters sysfs and drains LED workqueues first, then restores
	 * the GPLED registers to the exact values read during probe().
	 */
	mutex_lock(&data->lock);
	it8613e_write_gpled(data, data->init_map, data->init_ctrl);
	mutex_unlock(&data->lock);
	mutex_destroy(&data->lock);
}

static int it8613e_led_probe(struct platform_device *pdev)
{
	struct it8613e_led_data *data;
	unsigned short *base_p = dev_get_platdata(&pdev->dev);
	u8 cur_map = 0, cur_ctrl = 0;
	int err;

	if (!base_p)
		return -EINVAL;

	data = devm_kzalloc(&pdev->dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	mutex_init(&data->lock);
	data->base = *base_p;
	if (gpled == 1) {
		data->reg_map = IT8613E_REG_GPLED1_MAP;
		data->reg_ctrl = IT8613E_REG_GPLED1_CTRL;
	} else {
		data->reg_map = IT8613E_REG_GPLED2_MAP;
		data->reg_ctrl = IT8613E_REG_GPLED2_CTRL;
	}
	data->pin_val = (u8)(gpio_pin & 0x3f);

	/* Sync initial hardware state and shadow state */
	err = it8613e_read_gpled(data, &cur_map, &cur_ctrl);
	if (err) {
		mutex_destroy(&data->lock);
		return err;
	}
	data->init_map = cur_map;
	data->init_ctrl = cur_ctrl;
	data->saved_map = cur_map;
	data->saved_ctrl = cur_ctrl;

	/* Register cleanup BEFORE led_classdev so LIFO runs it AFTER led unregister */
	err = devm_add_action_or_reset(&pdev->dev, it8613e_led_cleanup, data);
	if (err)
		return err;

	data->cdev.name = "it8613e::power";
	data->cdev.max_brightness = LED_ON;
	data->cdev.flags = LED_RETAIN_AT_SHUTDOWN;
	if ((cur_map & 0x3f) == data->pin_val && cur_ctrl == GPLED_CTRL_FORCE_LOW)
		data->cdev.brightness = LED_OFF;
	else
		data->cdev.brightness = LED_ON;
	data->cdev.brightness_set_blocking = it8613e_led_brightness_set;
	data->cdev.blink_set = it8613e_led_blink_set;

	platform_set_drvdata(pdev, data);

	err = devm_led_classdev_register(&pdev->dev, &data->cdev);
	if (err)
		return err;

	dev_info(&pdev->dev,
		 "registered /sys/class/leds/%s (base=0x%02x, GPLED%u, pin=0x%02x, sleep_off=%d)\n",
		 data->cdev.name, data->base, gpled, data->pin_val,
		 READ_ONCE(sleep_off));
	return 0;
}

static int it8613e_led_suspend(struct device *dev)
{
	struct it8613e_led_data *data = dev_get_drvdata(dev);
	int err;

	mutex_lock(&data->lock);
	if (READ_ONCE(sleep_off)) {
		err = it8613e_write_gpled(data, data->pin_val, GPLED_CTRL_FORCE_LOW);
		if (err)
			dev_warn(dev, "failed to turn LED off on suspend: %d\n", err);
	}
	data->suspended = true;
	mutex_unlock(&data->lock);
	return 0;
}

static int it8613e_led_resume(struct device *dev)
{
	struct it8613e_led_data *data = dev_get_drvdata(dev);
	int err;

	mutex_lock(&data->lock);
	err = it8613e_write_gpled(data, data->saved_map, data->saved_ctrl);
	if (err)
		dev_warn(dev, "failed to restore LED state on resume: %d\n", err);
	data->suspended = false;
	mutex_unlock(&data->lock);
	return 0;
}

static const struct dev_pm_ops it8613e_led_pm_ops = {
	.suspend = pm_sleep_ptr(it8613e_led_suspend),
	.resume = pm_sleep_ptr(it8613e_led_resume),
	.poweroff = pm_sleep_ptr(it8613e_led_suspend),
	.restore = pm_sleep_ptr(it8613e_led_resume),
};

static struct platform_driver it8613e_led_driver = {
	.probe = it8613e_led_probe,
	.driver = {
		.name = DRVNAME,
		.pm = pm_sleep_ptr(&it8613e_led_pm_ops),
	},
};

static int __init it8613e_find_sio(unsigned short *found_base)
{
	static const unsigned short ports[] = { 0x2e, 0x4e };
	unsigned short expected = force_id ? force_id : IT8613E_CHIP_ID;
	int i;

	for (i = 0; i < ARRAY_SIZE(ports); i++) {
		unsigned short base = ports[i];
		u16 chip_id;
		int err;

		if (sio_port && sio_port != base)
			continue;

		err = superio_enter(base);
		if (err)
			continue;

		chip_id = (superio_inb(base, SIO_REG_DEVID_HI) << 8) |
			   superio_inb(base, SIO_REG_DEVID_LO);
		superio_exit(base, chip_id != 0x0000 && chip_id != 0xffff);

		if (chip_id == expected) {
			*found_base = base;
			return 0;
		}
	}

	return -ENODEV;
}

static const struct dmi_system_id it8613e_dmi_table[] = {
	{
		.ident = "TianBei N1 PRO",
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "TianBei"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "N1 PRO"),
		},
	},
	{ }
};
MODULE_DEVICE_TABLE(dmi, it8613e_dmi_table);

static int __init it8613e_led_init(void)
{
	unsigned short base;
	int err;

	if (sio_port && sio_port != 0x2e && sio_port != 0x4e) {
		pr_err("invalid sio_port=0x%x (must be 0x2e or 0x4e)\n", sio_port);
		return -EINVAL;
	}

	if (gpled != 1 && gpled != 2) {
		pr_err("invalid gpled=%u (must be 1 or 2)\n", gpled);
		return -EINVAL;
	}

	if (gpio_pin == 0 || gpio_pin > 0x3f) {
		pr_err("invalid gpio_pin=0x%x (must be 0x01..0x3f)\n", gpio_pin);
		return -EINVAL;
	}

	if (!force && !dmi_check_system(it8613e_dmi_table)) {
		pr_info("unsupported board (pass force=1 to bypass DMI board check)\n");
		return -ENODEV;
	}

	err = it8613e_find_sio(&base);
	if (err) {
		pr_debug("no matching ITE SuperIO chip found\n");
		return err;
	}

	err = platform_driver_register(&it8613e_led_driver);
	if (err)
		return err;

	it8613e_pdev = platform_device_register_data(NULL, DRVNAME,
						     PLATFORM_DEVID_NONE,
						     &base, sizeof(base));
	if (IS_ERR(it8613e_pdev)) {
		err = PTR_ERR(it8613e_pdev);
		platform_driver_unregister(&it8613e_led_driver);
		return err;
	}

	return 0;
}

static void __exit it8613e_led_exit(void)
{
	platform_device_unregister(it8613e_pdev);
	platform_driver_unregister(&it8613e_led_driver);
}

module_init(it8613e_led_init);
module_exit(it8613e_led_exit);

MODULE_AUTHOR("ceeb");
MODULE_DESCRIPTION("ITE IT8613E SuperIO GPLED Power LED driver");
MODULE_LICENSE("GPL");
MODULE_VERSION("1.0.0");
