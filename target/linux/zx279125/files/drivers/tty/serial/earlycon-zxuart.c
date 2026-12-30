// SPDX-License-Identifier: GPL-2.0-only
/* Early console for the ZTE variant of the PL011: data at 0x04, flags at 0x14. */
#include <linux/console.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/serial_core.h>

static void __init zxuart_putc(struct uart_port *port, unsigned char c)
{
	while (readl_relaxed(port->membase + 0x14) & 0x20)
		cpu_relax();
	writel_relaxed(c, port->membase + 0x04);
}

static void __init zxuart_write(struct console *con, const char *s, unsigned int n)
{
	struct earlycon_device *dev = con->data;

	uart_console_write(&dev->port, s, n, zxuart_putc);
}

static int __init zxuart_setup(struct earlycon_device *dev, const char *opt)
{
	if (!dev->port.membase)
		return -ENODEV;
	dev->con->write = zxuart_write;
	return 0;
}
EARLYCON_DECLARE(zxuart, zxuart_setup);
