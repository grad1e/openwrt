// SPDX-License-Identifier: GPL-2.0-only
/*
 * ZTE ZX279125 timers: 32-bit down counters at 25 MHz.
 * Timer 0 gives clock events, timer 1 is the clock source.
 * Register use follows the stock 2.6.32 kernel.
 */
#include <linux/clockchips.h>
#include <linux/clocksource.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/sched_clock.h>

#define T_MODE		0x04	/* 0 one-shot, 2 periodic */
#define T_LOAD		0x08
#define T_ENABLE	0x0c
#define T_UPDATE	0x10	/* flip the low 4 bits to apply */
#define T_BUSY		0x14
#define T_COUNT		0x18
#define T_RATE		25000000

static void __iomem *evt_base, *src_base;

static void zx_timer_stop(void __iomem *b)
{
	u32 v;

	writel(0, b + T_ENABLE);
	readl_poll_timeout_atomic(b + T_BUSY, v, !(v & 1), 0, 1000);
}

static void zx_timer_start(void __iomem *b, u32 load, u32 mode)
{
	zx_timer_stop(b);
	writel(load, b + T_LOAD);
	writel(mode, b + T_MODE);
	writel(readl(b + T_UPDATE) ^ 0xf, b + T_UPDATE);
	writel(1, b + T_ENABLE);
}

static int zx_evt_next(unsigned long cycles, struct clock_event_device *d)
{
	zx_timer_start(evt_base, cycles, 0);
	return 0;
}

static int zx_evt_periodic(struct clock_event_device *d)
{
	zx_timer_start(evt_base, DIV_ROUND_CLOSEST(T_RATE, HZ), 2);
	return 0;
}

static int zx_evt_shutdown(struct clock_event_device *d)
{
	zx_timer_stop(evt_base);
	return 0;
}

static struct clock_event_device zx_evt = {
	.name			= "zx279125-timer0",
	.features		= CLOCK_EVT_FEAT_ONESHOT | CLOCK_EVT_FEAT_PERIODIC,
	.rating			= 300,
	.set_next_event		= zx_evt_next,
	.set_state_periodic	= zx_evt_periodic,
	.set_state_oneshot	= zx_evt_shutdown,
	.set_state_shutdown	= zx_evt_shutdown,
};

static irqreturn_t zx_evt_irq(int irq, void *data)
{
	zx_evt.event_handler(&zx_evt);
	return IRQ_HANDLED;
}

static u64 notrace zx_sched_read(void)
{
	return ~readl_relaxed(src_base + T_COUNT);
}

static int __init zx279125_timer_init(struct device_node *np)
{
	void __iomem *crm;
	int irq, ret;

	evt_base = of_iomap(np, 0);
	src_base = of_iomap(np, 1);
	crm = of_iomap(np, 2);
	irq = irq_of_parse_and_map(np, 0);
	if (!evt_base || !src_base || !crm || !irq)
		return -EINVAL;

	/* clock gates for timer 0 and timer 1 */
	writel(readl(crm) | 3, crm);
	writel(readl(crm + 4) | 3, crm + 4);

	zx_timer_stop(evt_base);
	zx_timer_start(src_base, ~0, 2);

	sched_clock_register(zx_sched_read, 32, T_RATE);
	ret = clocksource_mmio_init(src_base + T_COUNT, "zx279125-timer1",
				    T_RATE, 300, 32, clocksource_mmio_readl_down);
	if (ret)
		return ret;

	ret = request_irq(irq, zx_evt_irq, IRQF_TIMER | IRQF_IRQPOLL,
			  "zx279125-timer0", &zx_evt);
	if (ret)
		return ret;
	zx_evt.cpumask = cpumask_of(0);
	zx_evt.irq = irq;
	clockevents_config_and_register(&zx_evt, T_RATE, 0xf, 0xffffffff);
	return 0;
}
TIMER_OF_DECLARE(zx279125, "zte,zx279125-timer", zx279125_timer_init);
