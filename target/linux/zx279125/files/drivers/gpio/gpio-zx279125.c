// SPDX-License-Identifier: GPL-2.0-only
/*
 * Input pins of the ZTE ZX279125, for the reset button. Reading only, on purpose:
 * pin 4 of the same block switches the power of the laser, so nothing outside the
 * fibre driver may set a pin. The LEDs have their own driver.
 */
#include <linux/gpio/driver.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/platform_device.h>

#define GPIO_DIR	0x00	/* 1 = output */
#define GPIO_LEVEL	0x14
#define PINS		16

struct zx_gpio {
	struct gpio_chip gc;
	void __iomem *base;
};

static int zx_gpio_get(struct gpio_chip *gc, unsigned int pin)
{
	struct zx_gpio *g = gpiochip_get_data(gc);

	return !!(readl(g->base + GPIO_LEVEL) & BIT(pin));
}

static int zx_gpio_get_direction(struct gpio_chip *gc, unsigned int pin)
{
	struct zx_gpio *g = gpiochip_get_data(gc);

	return readl(g->base + GPIO_DIR) & BIT(pin) ? GPIO_LINE_DIRECTION_OUT : GPIO_LINE_DIRECTION_IN;
}

/* U-Boot leaves the inputs as inputs. An output has another owner: hands off. */
static int zx_gpio_request(struct gpio_chip *gc, unsigned int pin)
{
	return zx_gpio_get_direction(gc, pin) == GPIO_LINE_DIRECTION_IN ? 0 : -EPERM;
}

static int zx_gpio_direction_input(struct gpio_chip *gc, unsigned int pin)
{
	return zx_gpio_request(gc, pin);
}

static int zx_gpio_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct resource *res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	struct zx_gpio *g;

	if (!res)
		return -EINVAL;
	g = devm_kzalloc(dev, sizeof(*g), GFP_KERNEL);
	if (!g)
		return -ENOMEM;
	/* shared with the LED and the fibre driver, so not reserved */
	g->base = devm_ioremap(dev, res->start, resource_size(res));
	if (!g->base)
		return -ENOMEM;
	g->gc.label = "zx279125";
	g->gc.parent = dev;
	g->gc.owner = THIS_MODULE;
	g->gc.base = -1;
	g->gc.ngpio = PINS;
	g->gc.request = zx_gpio_request;
	g->gc.get = zx_gpio_get;
	g->gc.get_direction = zx_gpio_get_direction;
	g->gc.direction_input = zx_gpio_direction_input;
	return devm_gpiochip_add_data(dev, &g->gc, g);
}

static const struct of_device_id zx_gpio_of[] = {
	{ .compatible = "zte,zx279125-gpio" },
	{ }
};

static struct platform_driver zx_gpio_driver = {
	.probe = zx_gpio_probe,
	.driver = { .name = "gpio-zx279125", .of_match_table = zx_gpio_of, .suppress_bind_attrs = true },
};
builtin_platform_driver(zx_gpio_driver);
