// SPDX-License-Identifier: GPL-2.0-only
/*
 * LEDs on GPIO pins of the ZTE ZX279125. Not a GPIO driver on purpose: pin 4 of
 * the same block switches the power of the laser, and nothing here offers it.
 */
#include <linux/io.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>

#define GPIO_DIR	0x00	/* 1 = output */
#define GPIO_SET	0x18
#define GPIO_CLR	0x1c
#define PIN_LASER	4
#define PINS		16	/* one register of pin functions: 2 bits each, 3 = GPIO */

struct zx_led {
	struct led_classdev cdev;
	void __iomem *gpio;
	u32 bit;
	bool low;	/* lit when the pin is 0 */
};

static void zx_led_set(struct led_classdev *cdev, enum led_brightness value)
{
	struct zx_led *led = container_of(cdev, struct zx_led, cdev);

	writel(led->bit, led->gpio + (!!value == led->low ? GPIO_CLR : GPIO_SET));
}

static int zx_leds_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	void __iomem *base[2];
	int i, ret;

	/* shared with the fibre driver and the serial link set-up, so not reserved */
	for (i = 0; i < 2; i++) {
		struct resource *res = platform_get_resource(pdev, IORESOURCE_MEM, i);

		if (!res)
			return -EINVAL;
		base[i] = devm_ioremap(dev, res->start, resource_size(res));
		if (!base[i])
			return -ENOMEM;
	}
	for_each_available_child_of_node_scoped(dev->of_node, np) {
		struct led_init_data init = { .fwnode = of_fwnode_handle(np) };
		struct zx_led *led;
		u32 pin;

		ret = of_property_read_u32(np, "reg", &pin);
		if (ret)
			return ret;
		if (pin >= PINS || pin == PIN_LASER)
			return dev_err_probe(dev, -EINVAL, "pin %u is not for a LED\n", pin);
		led = devm_kzalloc(dev, sizeof(*led), GFP_KERNEL);
		if (!led)
			return -ENOMEM;
		led->gpio = base[0];
		led->bit = BIT(pin);
		led->low = of_property_read_bool(np, "active-low");
		led->cdev.max_brightness = 1;
		led->cdev.brightness_set = zx_led_set;
		/* level first, then output, then hand the pin over: no flash of light */
		zx_led_set(&led->cdev, LED_OFF);
		writel(readl(base[0] + GPIO_DIR) | led->bit, base[0] + GPIO_DIR);
		writel(readl(base[1]) | 3 << (2 * pin), base[1]);
		ret = devm_led_classdev_register_ext(dev, &led->cdev, &init);
		if (ret)
			return ret;
	}
	return 0;
}

static const struct of_device_id zx_leds_of[] = {
	{ .compatible = "zte,zx279125-leds" },
	{ }
};

static struct platform_driver zx_leds_driver = {
	.probe = zx_leds_probe,
	.driver = { .name = "leds-zx279125", .of_match_table = zx_leds_of, .suppress_bind_attrs = true },
};
builtin_platform_driver(zx_leds_driver);
