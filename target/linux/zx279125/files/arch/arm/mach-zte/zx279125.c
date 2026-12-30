// SPDX-License-Identifier: GPL-2.0-only
/* ZTE ZX279125: single Cortex-A9, no L2 cache controller found. */
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/irqchip.h>
#include <linux/of.h>
#include <linux/reboot.h>
#include <asm/mach/arch.h>

#define ZX279125_IRQ_CFG	0x00803000

/* The stock kernel writes these two registers before setting up the GIC. */
static void __init zx279125_init_irq(void)
{
	void __iomem *base = ioremap(ZX279125_IRQ_CFG, 0x100);

	if (base) {
		writel(0x80000000, base + 0x50);
		writel(0x5500000a, base + 0x54);
		iounmap(base);
	}
	irqchip_init();
}

/* The stock kernel restarts the chip with the watchdog, in this order. */
static void __iomem *zx279125_crm, *zx279125_wdt;

static int zx279125_restart(struct sys_off_data *data)
{
	writel(readl(zx279125_crm) | 8, zx279125_crm);
	writel(1, zx279125_wdt + 0x10);
	writel(1, zx279125_wdt + 0x0c);
	writel(0xf0e, zx279125_wdt + 0x08);
	writel(0xf0e, zx279125_wdt + 0x04);
	writel(0xf0f, zx279125_wdt + 0x08);
	mdelay(1000);
	return NOTIFY_DONE;
}

static int __init zx279125_restart_init(void)
{
	if (!of_machine_is_compatible("zte,zx279125"))
		return 0;
	zx279125_crm = ioremap(0x94000000, 4);
	zx279125_wdt = ioremap(0x00800620, 0x20);
	if (!zx279125_crm || !zx279125_wdt)
		return -ENOMEM;
	return PTR_ERR_OR_ZERO(register_sys_off_handler(SYS_OFF_MODE_RESTART,
							SYS_OFF_PRIO_HIGH,
							zx279125_restart, NULL));
}
device_initcall(zx279125_restart_init);

static const char *const zx279125_dt_compat[] __initconst = {
	"zte,zx279125",
	NULL,
};

DT_MACHINE_START(ZX279125, "ZTE zx279125 (Device Tree)")
	.dt_compat	= zx279125_dt_compat,
	.init_irq	= zx279125_init_irq,
MACHINE_END
