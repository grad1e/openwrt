// SPDX-License-Identifier: GPL-2.0-only
/*
 * ZTE ZX279125 GPON MAC, for the common gpon_* ONU core. The laser is OFF by default.
 * Derived from zx279128_gpon.c by Herman Brule, https://github.com/alphaonex86/openwrt
 * commit 22b662b144c2 (GPL-2.0-only), changed for the ZX279125 (Optilink OP-XONT 71000).
 *
 * The laser: loading the module never turns it on. Only a write to the `laser` parameter
 * does, with a time limit, or "auto" without one, see zx_laser_auto(). Every fault turns it off and it
 * stays off until the next command. wr() refuses the values that would allow light, so
 * zx_laser_on() is the only code that can. The always-on bit (0xd8000 bit 0) is never set.
 * OMCI goes through the packet engine, owned by zx279125-eth.c. Customer data uses the same way, with one GEM port and one VLAN.
 */
#include <linux/bitmap.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/etherdevice.h>
#include <linux/err.h>
#include <linux/irqdomain.h>
#include <linux/of_irq.h>
#include <linux/panic_notifier.h>
#include <linux/reboot.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/jiffies.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/proc_fs.h>
#include <linux/random.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/timer.h>
#include <linux/unaligned.h>
#include "zx279125-pon.h"

#include "gpon_common.h"
#include "gpon_ploam.h"
#include "gpon_omci_core.h"
#include "gpon_omci_me.h"
#include "gpon_sn.h"

/* Chip level (offsets from 0x92000000). */
#define TOP_RAM_INIT		0x04001c	/* bits 3-0 written 1 start a RAM init and read 0 once done */
#define TOP_CAP			0x040020
#define TOP_DYING_GASP		0x040024	/* bit 15 re-detect, bit 16 watch the supply, bit 17 pulsed: forget a gasp */
#define TOP_INT			0x040040
#define TOP_INT_MASK		0x040044	/* 1 = masked */
#define TOP_INT_GPON		BIT(0)
#define TOP_INT_ROGUE		BIT(4)	/* rogue-ONU detect: stock opens it and only notes it */
#define TOP_INT_OPEN		(TOP_INT_GPON | TOP_INT_ROGUE)	/* stock also opens 0x8 and 0x80 (IDM): no handler here yet */
#define TOP_CTRL		0x040068	/* bit 15 dying gasp valid, bit 2 transmit path, bit 1 rogue detect */
/* MAC, downstream. */
#define MAC_INT			0x0c0000	/* ZX279125: reading clears it (measured), unlike the ZX279128 */
#define MAC_INT_MASK		0x0c0004	/* 1 = masked */
#define MAC_INT_PLOAM		BIT(7)
#define MAC_INT_ALL		0x1ef
#define MAC_INT_OPEN		0xfffffe10	/* stock's mask: every source but bit 4 */
#define MAC_BIP_CTRL		0x0c0008	/* bit 0 set around a read of MAC_BIP clears the counter */
#define MAC_RX_CFG		0x0c4000	/* bits 1-0 receive, 6-4 and 10-8 the frame sync thresholds */
#define MAC_RX_STATUS		0x0c4014
#define MAC_RX_LOS		BIT(5)
#define MAC_RX_LOF		BIT(4)
#define MAC_PLOAM_CFG		0x0c4024
#define MAC_BIP			0x0c4070
#define MAC_RX_PLOAM		0x0c4084	/* three big-endian words: ONU-ID, message ID, 10 octets */
#define MAC_RX_POP		0x0c4094	/* a write drops the message read */
#define MAC_AES_DS_KEY		0x0c80d0
#define MAC_AES_DS_SWITCH	0x0c80e4
#define MAC_GEM(port)		(0x0cc000 + 4 * (port))	/* bit 0 accepted, bit 1 encrypted */
#define MAC_GEM_PORTS		4096
#define ZX_DATA_POLL_TICKS	10
#define MAC_OMCC		0x0d0000	/* bits 31-20 the OMCC's GEM port, bit 0 OMCI to the CPU */
#define MAC_ETH_MAX		0x0d0004
#define MAC_OMCI_MAX		0x0d0008
/* MAC, upstream. */
#define MAC_ONU			0x0d4000	/* bits 2-0 the O-state, bits 23-16 the ONU-ID */
#define MAC_RAND_DELAY		0x0d4004	/* bits 7-0, units of 32 bytes */
#define MAC_RAND_DELAY_MAX	233
#define MAC_RAND_EN		0x0d4008
#define MAC_EQD			0x0d4014	/* bits 15-0 bytes, 20-16 frames, 23-21 bits */
#define MAC_START_CHECK		0x0d4018
#define MAC_PRE_EQD		0x0d4024	/* the pre-assigned delay, bytes */
#define MAC_RX_ALLOC_WR		0x0d4118	/* BWmap allocations to this ONU the MAC took (SN grants too), free-running */
#define MAC_TCONT0		0x0d407c	/* bit 12 enabled, bits 11-0 the Alloc-ID */
#define MAC_TCONT_PAIR(n)	(0x0d4080 + 4 * (((n) - 1) / 2))	/* odd n low half, even n high half */
#define MAC_TCONTS		32
#define MAC_TCONT_EN		BIT(12)
#define MAC_LASER		0x0d8000	/* bit 1: forced off */
#define MAC_SN			0x0d8040
#define MAC_US_GO		0x0d8048	/* write 1 to send; reads non-zero while busy */
#define MAC_US_DG_SENT		0x0d814c	/* bits 3-0: Dying_Gasp messages the MAC sent itself */
#define MAC_US_PLOAM		0x0d804c
#define MAC_US_REPEAT		0x0d8058	/* bits 17-16 the repeat count, bits 5-0 = 3 as stock */
#define MAC_PREAMBLE		0x0d80d4	/* bits: Type 1 << 18 | Type 2 << 10 | Type 3 (10 bits) */
#define MAC_PREAMBLE_PTN	0x0d80d8
#define MAC_DELIM_SIZE		0x0d80dc
#define MAC_DELIM		0x0d80e0
#define MAC_BOH_LATCH		0x0d80e4	/* write 1: the transmitter re-reads the preamble; reads back 0 */
#define MAC_POWER_LEVEL		0x0d8064	/* bits 1-0 */
#define US_AES_SWITCH		0x100020
#define US_AES_KEY		0x100038
#define US_PLI_MAX		0x100414
#define TM_TCONTS		0x160000	/* bits 2-0 the T-CONT class (1-6; 0 sends no GEM upstream), bit 3 a request */
#define TM_TCONT_CLASS_16	5	/* 16 T-CONTs, 800-byte PLI slice: stock's */

#define ZX_GPON_FRAME_BYTES	19440	/* one 125 us downstream frame at 1.24416 Gbit/s */
#define ZX_TICK_MS		10
#define ZX_US_FIFO		8
#define ZX_PLOAM_BURST		16
#define ZX_GRANT_POLL_TICKS	100
#define ZX_PON_MAC_INDEX	4	/* after the LAN ports' 0-3 */
#define GPIO_BASE		0x94404000
#define GPIO_LASER		BIT(4)	/* 1 = transmitter power off */
#define GPIO_TX_FAULT		BIT(10)	/* stock optical_signal_txfault_get */
#define GPIO_LEVEL		0x14
#define GPIO_SET		0x18
#define GPIO_CLEAR		0x1c
#define MAC_TX_EN		0x0d8004	/* bit 0 */
#define MAC_BURSTS		0x0d81e8	/* stock OptModuleOpenCounter: times the transmitter opened */
#define LASER_MAX_S		3700	/* one hour and a little */
#define LASER_BENCH_MAX_S	600
#define LASER_POWER_MS		50	/* transmitter power first, the MAC this much later */
#define LASER_ALONE_S		20	/* give up when the provider does not answer in O3 */
#define LASER_BURST_SLACK	16
#define AUTO_STEADY_S		2	/* the signal must be good this long before the laser goes on again */
#define AUTO_FIRST_S		10	/* first start: a provider that still holds our last connection ignored us when asked sooner */
#define AUTO_RETRY_S		30	/* after no answer: 30, 60, 120, 240, 300, 300... seconds */
#define AUTO_RETRY_MAX_S	300
/* Seen once on the fibre: registered, seven questions, the sync number, then silence for minutes and no
 * setup. Registering again with another sync number helped. Times are from the last OMCI message. */
#define AUTO_SETUP_S		20

enum zx_laser { LASER_OFF, LASER_POWER, LASER_ON };

struct zx_reg {
	u32 off, mask, val;
};

/* The MAC as stock's GPON module leaves it before it starts: O1, no ONU-ID, the default delimiter (the preamble:
 * zx_preamble()). */
static const struct zx_reg zx_mac_init[] = {
	{ MAC_ONU, 0x00ff0007, 0xff << 16 | GPON_O1_INITIAL }, { MAC_EQD, 0x00ffffff, 0 },
	{ MAC_DELIM, 0x00ffffff, 0xab5983 }, { MAC_DELIM_SIZE, 3, 3 },
	{ MAC_RX_CFG, 0x770, 0x520 }, { MAC_PLOAM_CFG, 0xf, 8 },
	{ TOP_CAP, 0x7ff, 0x100 }, { US_PLI_MAX, ~0u, 400 }, { TM_TCONTS, 0xf, TM_TCONT_CLASS_16 | 8 },
	{ TOP_CTRL, BIT(15) | BIT(1), BIT(15) | BIT(1) }, { MAC_BIP_CTRL, 1, 0 },
	{ MAC_START_CHECK, BIT(4), BIT(4) }, { MAC_RX_CFG, BIT(16), 0 },
	{ MAC_ETH_MAX, 0x3fff, 2000 }, { MAC_OMCI_MAX, 0x3fff, 2000 },
};

struct zx_pon {
	struct device *dev;
	void __iomem *base;
	int irq;
	void __iomem *gpio;
	u32 refused, laser_fixed, ploam_bad;
	enum zx_laser laser;
	bool bench;			/* no fibre allowed, no burst allowed */
	bool fault_idle;		/* level of the fault pin before power */
	unsigned long laser_until, laser_since, laser_heard;	/* jiffies: ticks can come late */
	u32 laser_ticks, laser_starts, bursts, bursts_seen, slots_seen;
	const char *laser_why;
	bool laser_auto;		/* on by itself, no time limit; any stop but the harmless ones ends it */
	u32 auto_fails, setup_fails;
	unsigned long omci_seen;
	unsigned long auto_next;
	spinlock_t lock;		/* the core is single-threaded: every call holds this */
	struct timer_list tick;
	struct gpon_ploam p;
	struct gpon_ploam_cfg cfg;
	struct omci_onu *onu;
	u8 sn[GPON_SN_BYTES];
	bool omcc;
	u16 omcc_gem;
	/* the bridge: channels as the provider made them over OMCI */
	DECLARE_BITMAP(down_want, MAC_GEM_PORTS);	/* downstream only: broadcast, multicast */
	DECLARE_BITMAP(down_on, MAC_GEM_PORTS);
	DECLARE_BITMAP(gem_marked, MAC_GEM_PORTS);	/* the provider named the channel in this session */
	bool data;
	u16 data_gem, data_vlan;
	bool data_match;		/* the provider set this channel up for our VLAN */
	const char *data_why;
	u8 us_fifo[ZX_US_FIFO][GPON_PLOAM_US_LEN];
	unsigned int us_head, us_count;
	u32 o5_lost;
	u64 bip;			/* bit errors seen; the MAC count is cleared by each reading */
	u32 grants_seen;		/* MAC_RX_ALLOC_WR at the last grant poll */
	u32 dg_sent;			/* MAC_US_DG_SENT at the last grant poll */
	u64 ploam_rx, ploam_tx, ploam_tx_dropped, omci_rx, omci_tx, omci_tx_fail, rx_foreign, rogue_irq;
};

static DEFINE_MUTEX(zx_pon_mutex);	/* zx_pon and zx_sn */
static bool zx_identity(struct zx_pon *pon);
static struct zx_pon *zx_pon;		/* the SoC's one MAC, for /proc and the sn parameter */
static u8 zx_sn[GPON_SN_BYTES];

static u32 rd(struct zx_pon *pon, u32 off)
{
	return readl(pon->base + off);
}

static bool zx_write_ok(u32 off, u32 val)
{
	if (off == MAC_LASER)
		return val == 2;		/* forced off, not always on */
	if (off == 0x0d8004)
		return !(val & 1);		/* transmitter not enabled */
	return true;
}

static void wr(struct zx_pon *pon, u32 off, u32 val)
{
	if (!zx_write_ok(off, val)) {
		pon->refused++;
		return;
	}
	writel(val, pon->base + off);
}

static bool zx_laser_off(struct zx_pon *pon)
{
	return (readl(pon->gpio) & GPIO_LASER) && (readl(pon->gpio + 0x14) & GPIO_LASER) &&
	       (rd(pon, MAC_LASER) & 3) == 2 && !(rd(pon, 0x0d8004) & 1);
}

static bool zx_laser_guard(struct zx_pon *pon)
{
	if (zx_laser_off(pon))
		return true;
	pon->laser_fixed++;
	writel(GPIO_LASER, pon->gpio + 0x18);
	writel(readl(pon->gpio) | GPIO_LASER, pon->gpio);
	wr(pon, 0x0d8004, 0);
	wr(pon, MAC_LASER, 2);
	return zx_laser_off(pon);
}

/* Power first: it works even when the MAC does not. */
static void zx_laser_cut(struct zx_pon *pon)
{
	writel(GPIO_LASER, pon->gpio + GPIO_SET);
	writel(readl(pon->gpio) | GPIO_LASER, pon->gpio);
	writel(2, pon->base + MAC_LASER);
	writel(0, pon->base + MAC_TX_EN);
	writel(0, pon->base + 0x0d800c);
	writel(0, pon->base + 0x0d80f4);
	writel(readl(pon->base + TOP_CTRL) & ~BIT(2), pon->base + TOP_CTRL);
}

static const char why_signal[] = "signal lost", why_alone[] = "the provider does not answer",
	why_provider[] = "stopped by the provider", why_sn[] = "new serial number",
	why_setup[] = "the provider sends no setup";

/* These stops say nothing bad about our transmitter: automatic mode may try again, once back in O3. */
static bool zx_laser_harmless(const char *why)
{
	return why == why_signal || why == why_alone || why == why_provider || why == why_sn ||
	       why == why_setup;
}

static void zx_laser_stop(struct zx_pon *pon, const char *why)
{
	u32 wait = AUTO_STEADY_S;

	zx_laser_cut(pon);
	if (pon->laser_auto && !zx_laser_harmless(why)) {
		pon->laser_auto = false;
		dev_warn(pon->dev, "automatic laser start ended: %s\n", why);
	}
	if (why == why_alone)
		wait = min_t(u32, AUTO_RETRY_S << min(pon->auto_fails++, 4u), AUTO_RETRY_MAX_S);
	if (why == why_setup) {
		if (pon->setup_fails)
			wait = min_t(u32, AUTO_RETRY_S << min(pon->setup_fails - 1, 4u), AUTO_RETRY_MAX_S);
		pon->setup_fails++;
		pon->onu->audit_reads = pon->onu->mds_adapt_reads;	/* another sync number now */
		omci_mds_walk(pon->onu);
		gpon_ploam_set_sn(&pon->p, pon->sn);	/* the same one: registers again from O1 */
	}
	pon->auto_next = jiffies + wait * HZ;
	if (pon->laser == LASER_OFF)
		return;
	pon->laser = LASER_OFF;
	pon->laser_why = why;
	pon->us_count = 0;
	dev_info(pon->dev, "laser off: %s\n", why);
}

/* Stock's transmit enable, in its order. The MAC then sends only in slots the provider gives. */
static void zx_laser_on(struct zx_pon *pon)
{
	writel(3, pon->base + 0x0d80e8);
	writel(1, pon->base + 0x0d80fc);
	writel(0x603, pon->base + 0x0d80e8);
	writel(readl(pon->base + TOP_CTRL) | BIT(2), pon->base + TOP_CTRL);
	writel(0, pon->base + MAC_LASER);
	writel(1, pon->base + MAC_TX_EN);
	writel(1, pon->base + 0x0d800c);
	writel(1, pon->base + 0x0d80f4);
}

static u32 zx_moved(struct zx_pon *pon, u32 off, u32 *seen)
{
	u32 now = rd(pon, off), d = now >= *seen ? now - *seen : now;

	*seen = now;
	return d;
}

static const char *zx_laser_fault(struct zx_pon *pon, u32 rx)
{
	u32 level = readl(pon->gpio + GPIO_LEVEL), mac = rd(pon, MAC_LASER) & 3;
	bool on = pon->laser == LASER_ON, no_signal = rx & (MAC_RX_LOS | MAC_RX_LOF);

	if (mac & 1)
		return "always-on bit is set";
	if (mac != (on ? 0 : 2) || (rd(pon, MAC_TX_EN) & 1) != on || (level & GPIO_LASER))
		return "the switches are not as set";
	if (!!(level & GPIO_TX_FAULT) != pon->fault_idle)
		return "transmitter fault pin";
	if (!pon->laser_auto && time_after(jiffies, pon->laser_until))
		return "time is up";
	if (pon->bench && !(rx & MAC_RX_LOS))
		return "fibre signal during a bench test";
	if (!pon->bench && no_signal)
		return why_signal;
	if (pon->p.state >= GPON_O7_EMERGENCY)
		return why_provider;
	return NULL;
}

/* Every tick while the laser is not off. */
static void zx_laser_tick(struct zx_pon *pon, u32 rx)
{
	const char *why = zx_laser_fault(pon, rx);
	u32 bursts, slots;

	if (!why && pon->laser == LASER_POWER && time_after(jiffies, pon->laser_since + msecs_to_jiffies(LASER_POWER_MS))) {
		pon->laser_ticks = 0;
		pon->bursts_seen = rd(pon, MAC_BURSTS);
		pon->slots_seen = rd(pon, MAC_RX_ALLOC_WR);
		zx_laser_on(pon);
		pon->laser = LASER_ON;
		dev_info(pon->dev, "laser on%s\n", pon->bench ? ", bench test" : "");
		return;
	}
	if (!why && pon->laser == LASER_ON && !(++pon->laser_ticks % 10)) {
		bursts = zx_moved(pon, MAC_BURSTS, &pon->bursts_seen);
		slots = zx_moved(pon, MAC_RX_ALLOC_WR, &pon->slots_seen);
		pon->bursts += bursts;
		if (bursts > (pon->bench ? 0 : 2 * slots + LASER_BURST_SLACK))
			why = "more bursts than slots given";
	}
	if (pon->p.state > GPON_O3_SERIAL)
		pon->laser_heard = jiffies;
	if (pon->p.state == GPON_O5_OPERATION)
		pon->auto_fails = 0;
	else
		pon->omci_seen = jiffies;
	if (pon->onu->provisioned)	/* kept over a lost signal: the provider then may skip the setup */
		pon->setup_fails = 0;
	else if (!why && pon->laser_auto && time_after(jiffies, pon->omci_seen + AUTO_SETUP_S * HZ))
		why = why_setup;
	if (!why && !pon->bench && time_after(jiffies, pon->laser_heard + LASER_ALONE_S * HZ))
		why = why_alone;
	if (why)
		zx_laser_stop(pon, why);
}

static int zx_laser_start(struct zx_pon *pon, bool bench, unsigned int s);

/* Every tick while the laser is off, after the check that it really is. */
static void zx_laser_auto(struct zx_pon *pon, u32 rx)
{
	unsigned long steady = jiffies + AUTO_STEADY_S * HZ;

	if (!pon->laser_auto)
		return;
	if ((rx & (MAC_RX_LOS | MAC_RX_LOF)) || pon->p.state != GPON_O3_SERIAL) {
		if (time_before(pon->auto_next, steady))
			pon->auto_next = steady;
		return;
	}
	if (time_after(jiffies, pon->auto_next) && zx_laser_start(pon, false, 1))
		pon->auto_next = jiffies + AUTO_RETRY_S * HZ;
}

static void fld(struct zx_pon *pon, u32 off, u32 mask, u32 val)
{
	wr(pon, off, (rd(pon, off) & ~mask) | (val & mask));
}

static void zx_regs(struct zx_pon *pon, const struct zx_reg *r, unsigned int n, bool on)
{
	for (; n; n--, r++)
		fld(pon, r->off, r->mask, on ? r->val : 0);
}

static u32 zx279128_mac_delay(u32 bytes)
{
	u32 frames = bytes / ZX_GPON_FRAME_BYTES;

	return (frames > 31 ? 31 : frames) << 16 | bytes % ZX_GPON_FRAME_BYTES;
}

/* Every registration (PLOAM) message, for tests: their numbers only, no serial and no password. */
static bool zx_ploam_log;
module_param_named(ploam_log, zx_ploam_log, bool, 0644);
MODULE_PARM_DESC(ploam_log, "write the number of every registration message to the log");

/* --- upstream PLOAM: one message at a time in the MAC, the rest wait here */
static void zx_us_drain(struct zx_pon *pon)
{
	while (pon->us_count && !rd(pon, MAC_US_GO)) {
		const u8 *m = pon->us_fifo[pon->us_head];
		int w;

		wr(pon, MAC_US_REPEAT, 1 << 16 | 3);
		for (w = 0; w < 3; w++)
			wr(pon, MAC_US_PLOAM + 4 * w, get_unaligned_be32(m + 4 * w));
		wr(pon, MAC_US_GO, 1);
		if (zx_ploam_log && m[1] != PLM_US_REI)
			dev_info(pon->dev, "upstream PLOAM message 0x%02x\n", m[1]);
		pon->us_head = (pon->us_head + 1) % ZX_US_FIFO;
		pon->us_count--;
		pon->ploam_tx++;
	}
}

static void zx_ploam_tx(void *sh, u8 queue, const u8 m[GPON_PLOAM_US_LEN])
{
	struct zx_pon *pon = sh;

	/* its Serial_Number_ONU and its idle PLOAM are the MAC's own */
	if (queue != PLM_US_QUEUE_URG)
		return;
	if (pon->us_count == ZX_US_FIFO) {
		pon->ploam_tx_dropped++;
		dev_warn_ratelimited(pon->dev, "upstream PLOAM 0x%02x dropped: %d already wait\n", m[1], ZX_US_FIFO);
		return;
	}
	memcpy(pon->us_fifo[(pon->us_head + pon->us_count++) % ZX_US_FIFO], m, GPON_PLOAM_US_LEN);
	zx_us_drain(pon);
}

/* Stock's preamble write, after each state change: the lengths in bits, Type 3 only from O3, then the re-read. */
static void zx_preamble(struct zx_pon *pon, enum gpon_ostate st)
{
	const struct gpon_ploam *p = &pon->p;
	u32 t3 = st >= GPON_O3_SERIAL ? min_t(u32, p->boh_t3, 127) : 0;

	wr(pon, MAC_PREAMBLE_PTN, p->boh_ptn);
	wr(pon, MAC_PREAMBLE, min_t(u32, p->boh_t1, 31) * 8 << 18 | min_t(u32, p->boh_t2, 31) * 8 << 10 | t3 * 8);
	wr(pon, MAC_BOH_LATCH, 1);
}

/* --- the core's ops */
static void zx_boh_write(void *sh, u32 cfg_word, const u8 *oh, u8 size)
{
	struct zx_pon *pon = sh;
	const struct gpon_ploam *p = &pon->p;

	/* level 3 is reserved: stock keeps the level it had */
	if (p->boh_power != 3)
		fld(pon, MAC_POWER_LEVEL, 3, p->boh_power);
	wr(pon, MAC_DELIM, p->boh_delim[0] << 16 | p->boh_delim[1] << 8 | p->boh_delim[2]);
	wr(pon, MAC_DELIM_SIZE, 3);
	/* a new serial-number response delay with each overhead, as stock */
	fld(pon, MAC_RAND_DELAY, 0xff, get_random_u32_below(MAC_RAND_DELAY_MAX));
	wr(pon, MAC_RAND_EN, 1);
	/* an Extended_Burst_Length in O3 changes no state: the preamble now; elsewhere the state write carries it */
	if (p->state == GPON_O3_SERIAL)
		zx_preamble(pon, p->state);
}

static u32 zx_min_delay(void *sh)
{
	return 0;
}

static void zx_set_eqd(void *sh, u32 multiframe, u32 intraframe)
{
	struct zx_pon *pon = sh;

	if (pon->p.state < GPON_O4_RANGING) {
		wr(pon, MAC_PRE_EQD, zx279128_mac_delay(multiframe * (GPON_PLOAM_EQD_FRAME_LEN / 8) + intraframe / 8));
		wr(pon, MAC_EQD, 0);
		return;
	}
	if (multiframe > 31)
		dev_warn_ratelimited(pon->dev, "equalization delay of %u frames: the MAC holds 31\n", multiframe);
	wr(pon, MAC_EQD, (intraframe % 8) << 21 | min(multiframe, 31u) << 16 | intraframe / 8);
}

static void zx_none(void *sh)
{
}

static void zx_set_hw_state(void *sh, enum gpon_ostate st)
{
	struct zx_pon *pon = sh;

	if ((rd(pon, MAC_ONU) & 7) == st)
		return;
	fld(pon, MAC_ONU, 7, st);
	zx_preamble(pon, st);
}

static bool zx_bridge;
module_param_named(bridge, zx_bridge, bool, 0644);
MODULE_PARM_DESC(bridge, "pass internet data between the LAN socket and the fibre");
static ushort zx_vlan = 100;
module_param_named(vlan, zx_vlan, ushort, 0644);
MODULE_PARM_DESC(vlan, "VLAN of the internet service (0: pass frames unchanged)");

static void zx_data_stop(struct zx_pon *pon, const char *why)
{
	int gem;

	pon->data_why = why;
	if (!pon->data)
		return;
	pon->data = false;
	zxe_pon_data_off();
	/* only bit 0: the provider sends the encryption mark once per registration */
	fld(pon, MAC_GEM(pon->data_gem), 1, 0);
	for_each_set_bit(gem, pon->down_on, MAC_GEM_PORTS)
		fld(pon, MAC_GEM(gem), 1, 0);
	bitmap_zero(pon->down_on, MAC_GEM_PORTS);
	dev_info(pon->dev, "internet data off: %s\n", why);
}

/* Follow what the provider set up. Called with the lock held, about ten times a second. */
static const u8 *zx_rec(struct zx_pon *pon, u16 class_id, u16 inst, int len)
{
	const struct omci_me_inst *e = pon->onu->store;
	int i;

	for (i = 0; i < OMCI_STORE_MAX; i++, e++)
		if (e->used && e->class_id == class_id && e->inst == inst && e->blen >= len)
			return e->body;
	return NULL;
}

/*
 * Seen at one provider: the interworking record points to a GEM port record that is never created.
 * There the record numbers are the port numbers, so the pointer is taken as the port, and the only
 * T-CONT that got an Alloc-ID as its time slots. With several T-CONTs there is no way to tell.
 */
static bool zx_implied_channel(struct zx_pon *pon, u16 port, struct omci_data_binding *b)
{
	u32 set = pon->onu->tcont_alloc_written;
	int k;

	if (!port || port >= 0xfff || port == pon->omcc_gem || hweight32(set) != 1)
		return false;
	k = __ffs(set);
	b->gem_present = true;
	b->gem_port = port;
	b->tcont_inst = 0x8000 + k;
	b->alloc_known = true;
	b->alloc_id = pon->onu->tcont_alloc[k];
	return true;
}

/* The two-way channel behind the bridge port that filters our VLAN, directly or through an 802.1p mapper. */
static bool zx_vlan_channel(struct zx_pon *pon, u16 vlan, struct omci_data_binding *b)
{
	const struct omci_me_inst *f = pon->onu->store;
	const u8 *r;
	u16 ptr;
	int i, k;

	for (i = 0; vlan && i < OMCI_STORE_MAX; i++, f++) {
		if (!f->used || f->class_id != OMCI_ME_VLAN_TAG_FILTER || f->blen < 26)
			continue;
		for (k = 0; k < min_t(int, f->body[25], 12); k++)
			if ((get_unaligned_be16(f->body + 2 * k) & 0xfff) == vlan)
				break;
		if (k == min_t(int, f->body[25], 12))
			continue;
		r = zx_rec(pon, OMCI_ME_MAC_BRIDGE_PORT, f->inst, 6);
		if (!r || (r[3] != 3 && r[3] != 5))
			continue;
		ptr = get_unaligned_be16(r + 4);
		if (r[3] == 3) {
			r = zx_rec(pon, OMCI_ME_PBIT_MAPPER, ptr, 4);
			if (!r)
				continue;
			ptr = get_unaligned_be16(r + 2);	/* priority 0 */
		}
		r = zx_rec(pon, OMCI_ME_GEM_IW_TP, ptr, 2);
		if (!r)
			continue;
		ptr = get_unaligned_be16(r);
		r = zx_rec(pon, OMCI_ME_GEM_CTP, ptr, 5);
		if (!r) {
			if (!zx_implied_channel(pon, ptr, b))
				continue;
			return true;
		}
		if (r[4] != GPON_GEM_BIDIR)
			continue;
		b->gem_present = true;
		b->gem_port = get_unaligned_be16(r) & 0xfff;
		b->tcont_inst = get_unaligned_be16(r + 2);
		k = b->tcont_inst - 0x8000;
		b->alloc_known = k >= 0 && k < OMCI_TCONT_MAX && (pon->onu->tcont_alloc_written >> k & 1);
		b->alloc_id = b->alloc_known ? pon->onu->tcont_alloc[k] : 0;
		return true;
	}
	return false;
}

/* Downstream-only channels: ME 268 with direction 2, as the core's store has them now. */
static void zx_down_update(struct zx_pon *pon)
{
	const struct omci_me_inst *e = pon->onu->store;
	int i, gem;

	bitmap_zero(pon->down_want, MAC_GEM_PORTS);
	for (i = 0; i < OMCI_STORE_MAX; i++, e++) {
		if (!e->used || e->class_id != OMCI_ME_GEM_CTP || e->blen < 5 || e->body[4] != 2)
			continue;
		gem = get_unaligned_be16(e->body);
		if (gem < MAC_GEM_PORTS && gem != pon->data_gem && gem != pon->omcc_gem)
			__set_bit(gem, pon->down_want);
	}
	if (bitmap_equal(pon->down_want, pon->down_on, MAC_GEM_PORTS))
		return;
	for_each_set_bit(gem, pon->down_on, MAC_GEM_PORTS)
		if (!test_bit(gem, pon->down_want))
			fld(pon, MAC_GEM(gem), 1, 0);
	for_each_set_bit(gem, pon->down_want, MAC_GEM_PORTS)
		if (!test_bit(gem, pon->down_on))
			fld(pon, MAC_GEM(gem), 1, 1);
	bitmap_copy(pon->down_on, pon->down_want, MAC_GEM_PORTS);
}

static void zx_data_update(struct zx_pon *pon)
{
	u16 vlan = READ_ONCE(zx_vlan);
	struct omci_data_binding b;
	const char *why = NULL;

	omci_data_binding_snapshot(pon->onu, pon->omcc_gem, 0xfff, &b);	/* the first channel */
	pon->data_match = zx_vlan_channel(pon, vlan, &b);
	if (!READ_ONCE(zx_bridge))
		why = "switched off";
	else if (vlan > 4094)
		why = "wrong VLAN number";
	else if (pon->laser != LASER_ON || pon->bench || pon->p.state != GPON_O5_OPERATION || !pon->omcc)
		why = "not registered";
	else if (!b.gem_present || b.gem_port >= MAC_GEM_PORTS)
		why = "no data channel from the provider yet";
	else if (!b.alloc_known || !pon->p.data_tcont_installed || b.alloc_id != pon->p.data_alloc)
		why = "the data channel has no time slots yet";
	if (why || (pon->data && (b.gem_port != pon->data_gem || vlan != pon->data_vlan)))
		zx_data_stop(pon, why ? why : "changed");
	if (why)
		return;
	if (pon->data) {
		zx_down_update(pon);
		return;
	}
	pon->data = true;
	pon->data_gem = b.gem_port;
	pon->data_vlan = vlan;
	pon->data_why = NULL;
	fld(pon, MAC_GEM(b.gem_port), 1, 1);
	zx_down_update(pon);
	zxe_pon_data_on(b.gem_port, pon->cfg.data_tcont, vlan);
	dev_info(pon->dev, "internet data on: channel %u, time slots %u, VLAN %u\n", b.gem_port, b.alloc_id, vlan);
}

/* What one activation installed: gone with the ONU-ID. */
static void zx_session_clear(struct zx_pon *pon)
{
	int i;

	zx_data_stop(pon, "not registered");
	/* the encryption marks too: the provider sends them again */
	for_each_set_bit(i, pon->gem_marked, MAC_GEM_PORTS)
		wr(pon, MAC_GEM(i), 0);
	bitmap_zero(pon->gem_marked, MAC_GEM_PORTS);
	wr(pon, MAC_TCONT0, 0);
	for (i = 1; i <= MAC_TCONTS; i += 2)
		wr(pon, MAC_TCONT_PAIR(i), 0);
	if (pon->omcc)
		wr(pon, MAC_GEM(pon->omcc_gem), 0);
	fld(pon, MAC_OMCC, 0xfff << 20, 0);
	pon->omcc = false;
	wr(pon, MAC_EQD, 0);
	pon->us_count = 0;
}

static void zx_set_hw_onu_id(void *sh, u8 onu_id)
{
	struct zx_pon *pon = sh;

	bool ranged = onu_id != GPON_PLOAM_ONU_ID_BROADCAST;

	fld(pon, MAC_ONU, 0xff << 16, onu_id << 16);
	if (!ranged)
		zx_session_clear(pon);
	/* slot 32 (Alloc-ID 254) answers serial-number grants only until an ONU-ID is assigned, as stock */
	fld(pon, MAC_TCONT_PAIR(32), 0x1fff << 16, ((ranged ? 0 : MAC_TCONT_EN) | 0xfe) << 16);
}

static void zx_on_below_o5(void *sh)
{
	struct zx_pon *pon = sh;

	pon->o5_lost++;
}

static void zx_rng(void *sh, u8 *out, unsigned int len)
{
	get_random_bytes(out, len);
}

static void zx_aes_stage_key(void *sh, const u8 key[16])
{
	struct zx_pon *pon = sh;
	int i;

	for (i = 0; i < 4; i++) {
		wr(pon, MAC_AES_DS_KEY + 4 * i, get_unaligned_be32(key + 4 * i));
		wr(pon, US_AES_KEY + 4 * i, get_unaligned_be32(key + 4 * i));
	}
	fld(pon, US_AES_SWITCH, BIT(30), BIT(30));
}

static void zx_aes_arm_switch(void *sh, u32 superframe)
{
	struct zx_pon *pon = sh;

	fld(pon, US_AES_SWITCH, 0x3fffffff, superframe);
	fld(pon, US_AES_SWITCH + 4, BIT(31), BIT(31));
	wr(pon, MAC_AES_DS_SWITCH, (superframe & 0x3fffffff) | BIT(30));
}

static int zx_install_omcc(void *sh, u16 gem)
{
	struct zx_pon *pon = sh;

	if (gem >= MAC_GEM_PORTS)
		return -EINVAL;
	fld(pon, MAC_OMCC, 0xfff << 20, gem << 20);
	wr(pon, MAC_GEM(gem), 1);
	pon->omcc = true;
	pon->omcc_gem = gem;
	return 0;
}

static int zx_install_tcont(void *sh, u8 tcont, u16 alloc)
{
	struct zx_pon *pon = sh;

	if (tcont > MAC_TCONTS || alloc > 0xfff)
		return -EINVAL;
	if (!tcont)
		wr(pon, MAC_TCONT0, MAC_TCONT_EN | alloc);
	else if (tcont & 1)
		fld(pon, MAC_TCONT_PAIR(tcont), 0x1fff, MAC_TCONT_EN | alloc);
	else
		fld(pon, MAC_TCONT_PAIR(tcont), 0x1fff << 16, (MAC_TCONT_EN | alloc) << 16);
	return 0;
}

static void zx_install_data_gem(void *sh, u16 gem)
{
	struct zx_pon *pon = sh;

	if (gem >= MAC_GEM_PORTS)
		return;
	__set_bit(gem, pon->gem_marked);
	fld(pon, MAC_GEM(gem), 1, 1);
}

static void zx_port_encrypt(void *sh, u16 port, bool encrypted)
{
	struct zx_pon *pon = sh;

	if (port >= MAC_GEM_PORTS)
		return;
	__set_bit(port, pon->gem_marked);
	fld(pon, MAC_GEM(port), BIT(1), encrypted ? BIT(1) : 0);
}

static int zx_ds_bip_errors(void *sh, u32 *count)
{
	struct zx_pon *pon = sh;

	wr(pon, MAC_BIP_CTRL, 1);
	*count = rd(pon, MAC_BIP);
	pon->bip += *count;
	wr(pon, MAC_BIP_CTRL, 0);
	return 0;
}

static bool zx_dg_watch = true;
module_param_named(dg_watch, zx_dg_watch, bool, 0644);
MODULE_PARM_DESC(dg_watch, "arm the supply watch at Ranging_Time (0: no Dying_Gasp is ever sent)");

/* The MAC sends its own Dying_Gasp: the core's template has no register here, the supply watch does.
 * A gasp the MAC saw before the arm is forgotten first (bit 15 cleared, bit 17 pulsed), as stock's re-detect does. */
static void zx_arm_dying_gasp(void *sh, const u8 m[GPON_PLOAM_US_LEN])
{
	if (!zx_dg_watch)
		return;
	fld(sh, TOP_DYING_GASP, BIT(15) | BIT(17), BIT(17));
	fld(sh, TOP_DYING_GASP, BIT(17), 0);
	fld(sh, TOP_DYING_GASP, BIT(16), BIT(16));
}

/* Every OMCI message, for tests. Private: it shows the serial number and what the provider sets. */
static bool zx_omci_log;
module_param_named(omci_log, zx_omci_log, bool, 0600);

/*
 * The last OMCI messages and state changes, in /proc/gpon_omci. Without the
 * list of items (MIB upload): it is long and says nothing about a problem.
 */
#define ZX_OMCI_KEEP	256
#define ZX_OMCI_SHOWN	40	/* without the trailer and the checksum */
struct zx_omci_rec {
	s64 ms;
	u8 kind;		/* i: from the provider, o: from us, s: new state */
	u8 data[ZX_OMCI_SHOWN];
};
static struct zx_omci_rec zx_omci_rec[ZX_OMCI_KEEP];
static u32 zx_omci_count;	/* all so far; the last ZX_OMCI_KEEP are there */
static s64 zx_omci_since;

/* with pon->lock */
static void zx_omci_keep(u8 kind, const u8 *data, unsigned int len)
{
	struct zx_omci_rec *r = &zx_omci_rec[zx_omci_count % ZX_OMCI_KEEP];

	if (kind != 's' && (data[2] & 0x1f) == OMCI_MT_MIB_UPLOAD_NX)
		return;
	memset(r, 0, sizeof(*r));
	r->ms = ktime_to_ms(ktime_get());
	r->kind = kind;
	memcpy(r->data, data, min_t(unsigned int, len, ZX_OMCI_SHOWN));
	zx_omci_count++;
}

static int zx_omci_list(struct seq_file *m, void *v)
{
	struct zx_omci_rec *copy = kvmalloc(sizeof(zx_omci_rec), GFP_KERNEL);
	u32 i, count;

	if (!copy)
		return -ENOMEM;
	spin_lock_bh(&zx_pon->lock);
	memcpy(copy, zx_omci_rec, sizeof(zx_omci_rec));
	count = zx_omci_count;
	spin_unlock_bh(&zx_pon->lock);
	seq_printf(m, "since %lld\n", zx_omci_since);
	for (i = count > ZX_OMCI_KEEP ? count - ZX_OMCI_KEEP : 0; i < count; i++) {
		const struct zx_omci_rec *r = &copy[i % ZX_OMCI_KEEP];

		seq_printf(m, "%u %lld %c %*phN\n", i + 1, r->ms, r->kind, r->kind == 's' ? 2 : ZX_OMCI_SHOWN, r->data);
	}
	kvfree(copy);
	return 0;
}

static void zx_omci_show(struct zx_pon *pon, const char *dir, const u8 *msg)
{
	zx_omci_keep(dir[0], msg, OMCI_LEN);
	if (zx_omci_log)
		dev_info(pon->dev, "omci %s %*phN\n", dir, OMCI_LEN, msg);
}

static bool zx_omci_send(struct zx_pon *pon, const u8 *msg)
{
	int ret = zxe_pon_omci_tx(msg, OMCI_LEN, pon->omcc_gem, 0);

	if (ret) {
		pon->omci_tx_fail++;
		dev_warn_ratelimited(pon->dev, "upstream OMCI not sent: %d\n", ret);
		return false;
	}
	pon->omci_tx++;
	zx_omci_show(pon, "out", msg);
	return true;
}

/* An OMCI message from the packet engine. The core checks its MIC and builds the answer. */
static void zx_pon_rx(void *priv, bool omci, u16 gem, const u8 *msg, unsigned int len)
{
	struct zx_pon *pon = priv;
	u8 resp[OMCI_LEN];

	spin_lock_bh(&pon->lock);
	if (!omci || len < OMCI_LEN || !pon->omcc || gem != pon->omcc_gem || pon->p.state != GPON_O5_OPERATION) {
		pon->rx_foreign++;
	} else {
		pon->omci_rx++;
		pon->omci_seen = jiffies;
		zx_omci_show(pon, "in ", msg);
		if (omci_onu_input(pon->onu, msg, OMCI_LEN, resp) == OMCI_LEN)
			zx_omci_send(pon, resp);
		if (omci_onu_owed_avc(pon->onu, resp) == OMCI_LEN && zx_omci_send(pon, resp))
			omci_onu_owed_avc_sent(pon->onu);
	}
	spin_unlock_bh(&pon->lock);
}

static void zx_report_oper_up(void *sh)
{
	struct zx_pon *pon = sh;
	u8 msg[OMCI_LEN];

	if (pon->omcc && omci_onu_emit_veip_up_avc(pon->onu, msg) == OMCI_LEN)
		zx_omci_send(pon, msg);
}

static void zx_trace(void *sh, enum gpon_ploam_ev ev, u32 a, u32 b)
{
	struct zx_pon *pon = sh;

	if (ev == GPON_PLOAM_EV_STATE) {
		zx_omci_keep('s', (u8[]){ a, b }, 2);
		dev_info(pon->dev, "PON state O%u => O%u\n", a, b);
	} else if (zx_ploam_log && ev == GPON_PLOAM_EV_DS)
		dev_info(pon->dev, "downstream PLOAM ONU-ID %u message 0x%02x\n", a, b);
}

static void zx_unsupported(void *sh, const char *kind, int cls, u32 val, const char *want, const u8 *data,
			   unsigned int len)
{
	struct zx_pon *pon = sh;

	dev_info_ratelimited(pon->dev, "unsupported %s %d 0x%x (want %s)\n", kind, cls, val, want ? want : "-");
}

static const struct gpon_ploam_ops zx_ops = {
	.ploam_tx = zx_ploam_tx, .boh_write = zx_boh_write, .get_min_delay = zx_min_delay, .set_eqd = zx_set_eqd,
	.us_ploam_flush = zx_none, .set_hw_state = zx_set_hw_state, .set_hw_onu_id = zx_set_hw_onu_id,
	.on_below_o5 = zx_on_below_o5, .o5_rearm_burst = zx_none, .analog_relock = zx_none,
	.o3_feed_reset = zx_none, .cdr_reseat = zx_none, .rng = zx_rng, .aes_stage_key = zx_aes_stage_key,
	.aes_arm_switch = zx_aes_arm_switch, .install_omcc = zx_install_omcc, .install_tcont = zx_install_tcont,
	.install_data_gem = zx_install_data_gem, .omci_report_oper_up = zx_report_oper_up,
	.ds_bip_errors = zx_ds_bip_errors, .port_encrypt = zx_port_encrypt, .arm_dying_gasp = zx_arm_dying_gasp,
	.trace = zx_trace, .unsupported = zx_unsupported,
};

/* The message buffer's own state says whether one waits: the interrupt flag is lost once read. */
static void zx_ploam_drain(struct zx_pon *pon)
{
	u32 now = jiffies_to_msecs(jiffies);
	unsigned int n;

	for (n = 0; n < ZX_PLOAM_BURST && (rd(pon, MAC_RX_POP) & 3) == 1; n++) {
		u8 m[GPON_PLOAM_DS_LEN] = { 0 };
		int w;

		for (w = 0; w < 3; w++)
			put_unaligned_be32(rd(pon, MAC_RX_PLOAM + 4 * w), m + 4 * w);
		wr(pon, MAC_RX_POP, 0);
		pon->ploam_rx++;
		gpon_ploam_ds(&pon->p, m, sizeof(m), now);
	}
	if (rd(pon, MAC_RX_POP) & 2) {	/* not a valid message: stock drops it too */
		wr(pon, MAC_RX_POP, 0);
		pon->ploam_bad++;
	}
}

static irqreturn_t zx_pon_irq(int irq, void *data)
{
	struct zx_pon *pon = data;

	if (!(rd(pon, TOP_INT) & ~rd(pon, TOP_INT_MASK) & TOP_INT_GPON))
		return IRQ_NONE;
	spin_lock_bh(&pon->lock);
	rd(pon, MAC_INT);		/* clears the flags */
	zx_ploam_drain(pon);
	zx_us_drain(pon);
	spin_unlock_bh(&pon->lock);
	return IRQ_HANDLED;
}

/*
 * LOS blinks while no usable light arrives. REG is on when registered (O5),
 * blinks while registering, and blinks fast when the provider has blocked us.
 */
static struct led_trigger *zx_led_reg, *zx_led_los;

static void zx_leds_update(const struct zx_pon *pon, bool lost)
{
	static int shown;	/* 0 = nothing yet */
	int want = 1 + 2 * pon->p.state + lost;

	if (want == shown)
		return;
	shown = want;
	if (lost)
		led_trigger_blink(zx_led_los, 500, 500);
	else
		led_trigger_event(zx_led_los, LED_OFF);
	if (pon->p.state == GPON_O5_OPERATION)
		led_trigger_blink(zx_led_reg, 500, 0);	/* steady: a plain "on" would go on blinking */
	else if (pon->p.state >= GPON_O7_EMERGENCY)
		led_trigger_blink(zx_led_reg, 100, 100);
	else if (!lost)
		led_trigger_blink(zx_led_reg, 500, 500);
	else
		led_trigger_event(zx_led_reg, LED_OFF);
}

static void zx_pon_tick(struct timer_list *t)
{
	struct zx_pon *pon = timer_container_of(pon, t, tick);
	u32 now = jiffies_to_msecs(jiffies), rx;

	spin_lock(&pon->lock);
	if (pon->laser != LASER_OFF) {
		zx_laser_tick(pon, rd(pon, MAC_RX_STATUS));
	} else if (!zx_laser_guard(pon)) {
		fld(pon, MAC_RX_CFG, 3, 0);
		wr(pon, MAC_INT_MASK, ~0u);
		spin_unlock(&pon->lock);
		dev_err(pon->dev, "the laser does not stay off: stopped\n");
		return;
	}
	zx_ploam_drain(pon);	/* in case an interrupt was missed */
	rx = rd(pon, MAC_RX_STATUS);
	gpon_ploam_tick(&pon->p);
	gpon_ploam_sn_changed(&pon->p, now);
	gpon_ploam_poll_provision(&pon->p, now);
	gpon_ploam_poll_los(&pon->p, rx & MAC_RX_LOS, rx & MAC_RX_LOF, now);
	gpon_ploam_poll_keepalive(&pon->p, now);
	gpon_ploam_poll_rei(&pon->p, now);
	if (pon->laser == LASER_OFF)
		zx_laser_auto(pon, rx);
	if (!(pon->p.ticks % ZX_DATA_POLL_TICKS))
		zx_data_update(pon);
	if (!(pon->p.ticks % ZX_GRANT_POLL_TICKS)) {
		u32 grants = rd(pon, MAC_RX_ALLOC_WR);
		u32 dg = rd(pon, MAC_US_DG_SENT) & 0xf;

		gpon_ploam_poll_grants(&pon->p, grants - pon->grants_seen, now);
		pon->grants_seen = grants;
		if (dg != pon->dg_sent)
			dev_warn_ratelimited(pon->dev, "the MAC sent a Dying_Gasp (counter %u -> %u)\n", pon->dg_sent, dg);
		pon->dg_sent = dg;
	}
	zx_us_drain(pon);
	zx_leds_update(pon, rx & (MAC_RX_LOS | MAC_RX_LOF));
	spin_unlock(&pon->lock);
	mod_timer(&pon->tick, jiffies + msecs_to_jiffies(ZX_TICK_MS));
}

static int zx_gpon_show(struct seq_file *m, void *v)
{
	struct zx_pon *pon = zx_pon;
	struct zxe_pon_data_stats st;
	u32 rx, frames, lost;
	int i;

	zxe_pon_data_get(&st);
	zxe_pon_counts(&frames, &lost);
	spin_lock_bh(&pon->lock);
	rx = rd(pon, MAC_RX_STATUS);
	seq_printf(m, "laser_off:   %d forced_off=%u refused_writes=%u\n", zx_laser_off(pon), pon->laser_fixed,
		   pon->refused);
	seq_printf(m, "laser:       %s%s left=%us starts=%u bursts=%u fault_pin=%d auto=%d last_stop=%s\n",
		   pon->laser == LASER_ON ? "ON" : pon->laser == LASER_POWER ? "power" : "off", pon->bench ? " bench" : "",
		   pon->laser != LASER_OFF && !pon->laser_auto && time_before(jiffies, pon->laser_until) ?
		   jiffies_to_msecs(pon->laser_until - jiffies) / 1000 : 0, pon->laser_starts, pon->bursts,
		   !!(readl(pon->gpio + GPIO_LEVEL) & GPIO_TX_FAULT), pon->laser_auto, pon->laser_why ? pon->laser_why : "-");
	seq_printf(m, "onu_state:   O%u\nonu_id:      %u\nfiber:       los=%d lof=%d\n", pon->p.state, pon->p.onu_id,
		   !!(rx & MAC_RX_LOS), !!(rx & MAC_RX_LOF));
	seq_printf(m, "omcc:        %s gem=%u\n", pon->omcc ? "up" : "down", pon->omcc_gem);
	seq_printf(m, "ploam:       rx=%llu bad=%u queued=%llu tx_dropped=%llu\n", pon->ploam_rx, pon->ploam_bad, pon->ploam_tx,
		   pon->ploam_tx_dropped);
	seq_printf(m, "omci:        rx=%llu tx=%llu tx_fail=%llu foreign=%llu\n", pon->omci_rx, pon->omci_tx,
		   pon->omci_tx_fail, pon->rx_foreign);
	/* where OMCI goes: good messages at the MAC, passed and trapped by the classifier, frames at the CPU */
	seq_printf(m, "downstream:  mac=%u passed=%u trapped=%u cpu=%u unused=%u\n", rd(pon, 0xd0050), rd(pon, 0x14c3cc),
		   rd(pon, 0x14c3d0), frames, lost);
	seq_printf(m, "engine:      limits ok=%u drop=%u trap=%u sched in=%u out=%u to_mac=%#x\n", rd(pon, 0x15409c),
		   rd(pon, 0x154094), rd(pon, 0x154098), rd(pon, 0x15c200), rd(pon, 0x15c204), rd(pon, 0x1600dc));
	seq_printf(m, "grants:      %u\n", rd(pon, MAC_RX_ALLOC_WR));
	if (pon->data)
		seq_printf(m, "internet:    on gem=%u vlan=%u down_only=%u channel=%s\n", pon->data_gem, pon->data_vlan,
			   bitmap_weight(pon->down_on, MAC_GEM_PORTS), pon->data_match ? "for-this-vlan" : "first");
	else
		seq_printf(m, "internet:    off, %s\n", pon->data_why ? pon->data_why : "starting");
	seq_printf(m, "bridge:      up=%u up_dropped=%u down=%u down_dropped=%u other_vlan=%u waiting=%u broken=%u%s\n", st.up,
		   st.up_drop, st.down, st.down_drop, st.other, st.depth, st.stuck,
		   st.stuck_now ? " NOW" : "");
	seq_printf(m, "traffic:     up_bytes=%llu down_bytes=%llu\n", st.up_bytes, st.down_bytes);
	seq_printf(m, "link:        lost=%u bip=%llu bip_on=%d\n", pon->o5_lost, pon->bip, !!pon->p.rei_interval_ms);
	for (i = 0; i < ZXE_VLANS && st.seen[i]; i++)
		if (st.vid[i] == 0xffff)
			seq_printf(m, "other_vlan:  none (no tag) frames=%u\n", st.seen[i]);
		else
			seq_printf(m, "other_vlan:  %u frames=%u\n", st.vid[i], st.seen[i]);
	spin_unlock_bh(&pon->lock);
	return 0;
}

/* The number the MAC would answer serial-number grants with. Its transmitter stays off here. */
static void zx_mac_identity(struct zx_pon *pon)
{
	wr(pon, MAC_SN, get_unaligned_be32(pon->sn));
	wr(pon, MAC_SN + 4, get_unaligned_be32(pon->sn + 4));
}

static int zx_mac_start(struct zx_pon *pon)
{
	u32 v;
	int i;

	if (readl_poll_timeout(pon->base + TOP_RAM_INIT, v, !(v & 0xf), 10, 10000)) {
		dev_err(pon->dev, "the MAC's RAM init never completed (0x%08x)\n", v);
		return -ETIMEDOUT;
	}
	zx_regs(pon, zx_mac_init, ARRAY_SIZE(zx_mac_init), true);
	zx_preamble(pon, GPON_O1_INITIAL);
	for (i = 0; i < MAC_GEM_PORTS; i++)
		wr(pon, MAC_GEM(i), 0);
	rd(pon, MAC_INT);
	wr(pon, MAC_INT_MASK, MAC_INT_OPEN);
	zx_mac_identity(pon);
	/* a driver removed while registered leaves its slots, and slot 32 off: then no invitation is ever seen */
	zx_set_hw_onu_id(pon, GPON_PLOAM_ONU_ID_BROADCAST);
	fld(pon, MAC_RX_CFG, 3, 3);
	fld(pon, MAC_OMCC, 1, 1);
	return 0;
}

/* A new serial number is a new unit to the OLT: the activation and the MIB start over. */
static int zx_sn_set(const char *val, const struct kernel_param *kp)
{
	char text[GPON_SN_TEXT_LEN + 1] = "";
	u8 parsed[GPON_SN_BYTES];

	if (strcspn(val, "\n") != GPON_SN_TEXT_LEN)
		return -EINVAL;
	memcpy(text, val, GPON_SN_TEXT_LEN);
	if (gpon_sn_parse(text, parsed) || !gpon_sn_is_set(parsed))
		return -EINVAL;
	mutex_lock(&zx_pon_mutex);
	memcpy(zx_sn, parsed, sizeof(zx_sn));
	if (zx_pon) {
		spin_lock_bh(&zx_pon->lock);
		memcpy(zx_pon->sn, zx_sn, sizeof(zx_sn));
		gpon_ploam_set_sn(&zx_pon->p, zx_sn);
		/* a new identity, the same panel */
		zx_laser_stop(zx_pon, why_sn);
		omci_onu_reinit(zx_pon->onu, zx_sn, get_random_u8());
		zx_pon->setup_fails = 0;
		zx_identity(zx_pon);
		zx_mac_identity(zx_pon);
		spin_unlock_bh(&zx_pon->lock);
	}
	mutex_unlock(&zx_pon_mutex);
	return 0;
}

static int zx_sn_get(char *buf, const struct kernel_param *kp)
{
	char text[GPON_SN_TEXT_LEN + 1] = "";

	mutex_lock(&zx_pon_mutex);
	if (gpon_sn_is_set(zx_sn))
		gpon_sn_format(zx_sn, text);
	mutex_unlock(&zx_pon_mutex);
	return sysfs_emit(buf, "%s\n", text);
}

static const struct kernel_param_ops zx_sn_ops = { .set = zx_sn_set, .get = zx_sn_get };
module_param_cb(sn, &zx_sn_ops, NULL, 0644);
MODULE_PARM_DESC(sn, "G.984.3 serial number, AAAAhhhhhhhh; without one the unit never answers the OLT");

static char *equipment, *hwver, *swver;
module_param(equipment, charp, 0444);
MODULE_PARM_DESC(equipment, "device name told to the provider, as on the unit; needed for the laser");
module_param(hwver, charp, 0444);
MODULE_PARM_DESC(hwver, "hardware version told to the provider");
module_param(swver, charp, 0444);
MODULE_PARM_DESC(swver, "software version told to the provider");

/* This unit's own names. The core's defaults are another brand's and must not reach a provider. */
/* The login some providers ask for (class 65530). Not readable in /sys: it can belong to a customer. */
static char *loid, *loid_password;
module_param(loid, charp, 0);
MODULE_PARM_DESC(loid, "login ID for the provider (LOID), 24 characters at most");
module_param(loid_password, charp, 0);
MODULE_PARM_DESC(loid_password, "password for the login ID, 12 characters at most");
static uint ip_hosts = 10;		/* as stock: class 134, numbers 0 to 9 */
module_param(ip_hosts, uint, 0444);
MODULE_PARM_DESC(ip_hosts, "router connections reported to the provider, 0 to 10");

/* As the stock gpon_omci: the login record, and room for router connections. */
static bool zx_records(struct zx_pon *pon)
{
	static const u8 capability[4] = { 0, 0, 1, 0 };
	u8 inst[2 * OMCI_IP_HOST_MAX], mac[OMCI_IP_HOST_MAX] = { 0 };
	const char *why;
	uint i;

	memcpy(pon->onu->cap.ctc, capability, sizeof(capability));
	if (!ip_hosts)
		return true;
	if (ip_hosts > OMCI_IP_HOST_MAX)
		return false;
	for (i = 0; i < ip_hosts; i++)
		put_unaligned_be16(i, inst + 2 * i);
	if (omci_onu_declare_ip_hosts_be(pon->onu, inst, 2 * ip_hosts, mac, ip_hosts, &why) == OMCI_UNI_DECL_OK)
		return true;
	dev_err(pon->dev, "router connections refused: %s\n", why);
	return false;
}

static bool zx_identity(struct zx_pon *pon)
{
	struct omci_identity *id = &pon->onu->id;
	static const u8 omcc[1] = { 0xa0 };	/* as the stock gpon_omci (ONU2-G) */
	static const u8 none[20];

	memcpy(id->operator_id, "\0CTC", sizeof(id->operator_id));	/* as stock */
	return omci_id_set(id, OMCI_ID_VENDOR, pon->sn, 4) &&
	       omci_id_set_str(id, OMCI_ID_EQUIPMENT, equipment ? equipment : "") &&
	       omci_id_set_str(id, OMCI_ID_HW_VERSION, hwver ? hwver : "") &&
	       omci_id_set_str(id, OMCI_ID_SW_VERSION0, swver ? swver : "") &&
	       omci_id_set_str(id, OMCI_ID_SW_VERSION1, swver ? swver : "") &&
	       omci_id_set(id, OMCI_ID_PRODUCT_CODE, none, 2) &&
	       omci_id_set(id, OMCI_ID_OMCC_VERSION, omcc, 1) &&
	       omci_id_set_str(id, OMCI_ID_LOID, loid ? loid : "") &&
	       omci_id_set_str(id, OMCI_ID_LOID_PASSWD, loid_password ? loid_password : "");
}

/* "off", "auto", "on SECONDS" or "bench SECONDS" (no fibre: tests that nothing is sent without a slot) */
static int zx_laser_start(struct zx_pon *pon, bool bench, unsigned int s)
{
	u32 rx = rd(pon, MAC_RX_STATUS);

	if (pon->laser != LASER_OFF)
		return -EBUSY;
	if (!s || s > (bench ? LASER_BENCH_MAX_S : LASER_MAX_S))
		return -ERANGE;
	if (!gpon_sn_is_set(pon->sn) || !equipment || !*equipment)
		return -ENOKEY;
	if (!zx_laser_guard(pon))
		return -EIO;
	if (bench ? !(rx & MAC_RX_LOS) : (rx & (MAC_RX_LOS | MAC_RX_LOF)) || pon->p.state != GPON_O3_SERIAL)
		return -ENOLINK;
	pon->bench = bench;
	pon->fault_idle = readl(pon->gpio + GPIO_LEVEL) & GPIO_TX_FAULT;
	pon->laser_until = jiffies + s * HZ;
	pon->laser_ticks = 0;
	pon->laser_since = jiffies;
	pon->laser_heard = jiffies;
	pon->laser_why = NULL;
	pon->laser_starts++;
	pon->us_count = 0;
	pon->laser = LASER_POWER;
	writel(GPIO_LASER, pon->gpio + GPIO_CLEAR);	/* power; the MAC still forces it dark */
	return 0;
}

static int zx_laser_set(const char *val, const struct kernel_param *kp)
{
	unsigned int s = 0;
	bool bench = false, off = sysfs_streq(val, "off"), automatic = sysfs_streq(val, "auto");
	int ret = 0;

	if (sscanf(val, "bench %u", &s) == 1)
		bench = true;
	else if (sscanf(val, "on %u", &s) != 1 && !off && !automatic)
		return -EINVAL;
	mutex_lock(&zx_pon_mutex);
	if (!zx_pon) {			/* also while loading: never on from the insmod line */
		ret = -ENODEV;
	} else {
		spin_lock_bh(&zx_pon->lock);
		if (automatic) {	/* goes on from the timer, when there is a steady signal */
			if (!gpon_sn_is_set(zx_pon->sn) || !equipment || !*equipment) {
				ret = -ENOKEY;
			} else if (zx_pon->laser != LASER_OFF) {
				ret = -EBUSY;
			} else {
				zx_pon->laser_auto = true;
				zx_pon->auto_fails = 0;
				zx_pon->setup_fails = 0;
				zx_pon->auto_next = jiffies + AUTO_FIRST_S * HZ;
			}
		} else if (!off) {
			ret = zx_laser_start(zx_pon, bench, s);
			if (!ret)
				zx_pon->laser_auto = false;
		}
		else
			zx_laser_stop(zx_pon, "command");
		spin_unlock_bh(&zx_pon->lock);
	}
	mutex_unlock(&zx_pon_mutex);
	return ret;
}

static const struct kernel_param_ops zx_laser_ops = { .set = zx_laser_set };
module_param_cb(laser, &zx_laser_ops, NULL, 0200);
MODULE_PARM_DESC(laser, "off | auto | on SECONDS | bench SECONDS");

static u8 zx_pw[GPON_PLOAM_PASSWORD_LEN];

static int zx_pw_set(const char *val, const struct kernel_param *kp)
{
	u8 pw[GPON_PLOAM_PASSWORD_LEN];

	if (gpon_ploam_password_parse(val, pw))
		return -EINVAL;
	mutex_lock(&zx_pon_mutex);
	memcpy(zx_pw, pw, sizeof(zx_pw));
	if (zx_pon) {
		spin_lock_bh(&zx_pon->lock);
		gpon_ploam_set_password(&zx_pon->p, zx_pw);
		spin_unlock_bh(&zx_pon->lock);
	}
	mutex_unlock(&zx_pon_mutex);
	return 0;
}

static const struct kernel_param_ops zx_pw_ops = { .set = zx_pw_set };
module_param_cb(password, &zx_pw_ops, NULL, 0200);
MODULE_PARM_DESC(password, "PLOAM password, if the provider asks for one; cannot be read back");

/* Kernel crash or restart: dark at once, no locks. */
static int zx_laser_notify(struct notifier_block *nb, unsigned long ev, void *p)
{
	if (zx_pon)
		zx_laser_cut(zx_pon);
	return NOTIFY_DONE;
}

static struct notifier_block zx_panic_nb = { .notifier_call = zx_laser_notify, .priority = INT_MAX };
static struct notifier_block zx_reboot_nb = { .notifier_call = zx_laser_notify, .priority = INT_MAX };

static bool linkinit = true;
module_param(linkinit, bool, 0444);
MODULE_PARM_DESC(linkinit, "set the fibre serial link and pins as the stock kernel does");

/*
 * Serial link and pins, from the stock kernel's serdes_config() and zx_pon_clk_reset_init().
 * U-Boot leaves the pin selection unset and one bit of +0x148 different: receiving works like
 * that, sending was not answered. Clocks and trims are left as U-Boot set them. Called with the laser off.
 */
static int zx_link_init(struct device *dev)
{
	static const u32 link[][2] = {
		{ 0x000, 0x140040c0 }, { 0x004, 0 }, { 0x008, 0 }, { 0x00c, 0x10 }, { 0x010, 0 },
		{ 0x014, 0x02028000 }, { 0x018, 0 }, { 0x140, 0 }, { 0x144, 0 }, { 0x148, 0x10880000 },
		{ 0x14c, 0 }, { 0x150, 0 }, { 0x154, 0 }, { 0x280, 0x4de8 }, { 0x284, 0 }, { 0x288, 0 },
		{ 0x28c, 0 }, { 0x290, 0 }, { 0x2c0, 0x410000 }, { 0x2c4, 0 }, { 0x2c8, 0x7eccd000 },
		{ 0x2cc, 0 }, { 0x2d0, 0 },
	};
	static const u32 pins[][2] = {
		{ 0x90, 0x0142851a }, { 0x94, 0x0002850a }, { 0x9c, 0x0326850a }, { 0xb4, 0x0d5ab51a }, { 0xb8, 0x0002b56a },
	};
	void __iomem *crm = ioremap(0x94000000, 0x100), *pad = ioremap(0x94200000, 0x100);
	void __iomem *phy = ioremap(0x9fe00000, 0x300);
	int i, ret = -ENOMEM, bad = 0;
	u32 v;

	if (!crm || !pad || !phy)
		goto out;
	for (i = 0; i < ARRAY_SIZE(link); i++)
		bad += readl(phy + link[i][0]) != link[i][1];
	if (bad) {
		v = readl(crm + 8);
		writel(v & ~BIT(4), crm + 8);	/* link in reset, stock's order */
		writel(v | BIT(5), crm + 8);
		for (i = 0; i < ARRAY_SIZE(link); i++)
			writel(link[i][1], phy + link[i][0]);
		msleep(1000);
		writel(readl(crm + 8) | BIT(4), crm + 8);
	}
	writel((readl(crm + 0xc) & ~(0xf << 17)) | 5 << 17, crm + 0xc);
	for (i = 0; i < ARRAY_SIZE(pins); i++)
		writel(pins[i][1], pad + pins[i][0]);
	dev_info(dev, "serial link: %d values changed\n", bad);
	/* measured: only bit 19 of the pin selection stays, and the pin registers read 0, as if not there */
	bad = !(readl(crm + 0xc) & BIT(19));
	for (i = 0; i < ARRAY_SIZE(link); i++)
		bad += readl(phy + link[i][0]) != link[i][1];
	if (bad)
		dev_err(dev, "serial link: %d values did not stay\n", bad);
	ret = bad ? -EIO : 0;
out:
	if (crm)
		iounmap(crm);
	if (pad)
		iounmap(pad);
	if (phy)
		iounmap(phy);
	return ret;
}

/*
 * The optical chip (GN25L95) on its I2C bus, for the status page. Read only: the one thing sent is the number of the
 * register to read. Nothing here touches the laser or the MAC. The controller is as U-Boot left it.
 */
#define I2C_BASE		0x9a102000
#define I2C_CMD			0x04
#define  I2C_CMD_WRITE		0x41
#define  I2C_CMD_IDLE		0x01
#define  I2C_CMD_READ		0x51
#define I2C_ADDR_HI		0x0c
#define I2C_ADDR		0x10
#define I2C_TX_CTRL		0x1c	/* bit 7 empties the buffer */
#define I2C_RX_CTRL		0x20
#define I2C_DATA		0x24
#define I2C_STATUS		0x28	/* bits 3-1 errors, bit 6 busy; 0x80 clears */
#define I2C_TX_STATE		0x2c	/* bit 1 empty */
#define I2C_RX_STATE		0x30
#define OPT_SLAVE		0x51
#define OPT_LIMITS		20	/* words from register 0: five readings, each high alarm, low alarm, high warning, low warning */
#define OPT_LIVE		96
#define OPT_VALUES		5	/* temperature, supply, laser current, light out, light in */

static DEFINE_MUTEX(zx_opt_mutex);
static u16 zx_opt_limits[OPT_LIMITS], zx_opt_live[OPT_VALUES];
static bool zx_opt_known;		/* the limits were read; they never change */
static int zx_opt_ret = -EAGAIN;
static unsigned long zx_opt_at;

static void zx_opt_begin(void __iomem *i)
{
	writel(readl(i + I2C_TX_CTRL) | BIT(7), i + I2C_TX_CTRL);
	writel(readl(i + I2C_RX_CTRL) | BIT(7), i + I2C_RX_CTRL);
	writel(0, i + I2C_ADDR_HI);
	writel(OPT_SLAVE, i + I2C_ADDR);
}

static int zx_opt_byte(void __iomem *i, u8 reg)
{
	int n, ret = -EIO;
	u32 st;

	zx_opt_begin(i);
	writel(reg, i + I2C_DATA);
	writel(I2C_CMD_WRITE, i + I2C_CMD);
	for (n = 0; ; n++) {
		usleep_range(50, 100);
		st = readl(i + I2C_STATUS);
		if ((st & 0x0e) || n > 100)
			goto out;
		if ((readl(i + I2C_TX_STATE) & 2) && !(st & BIT(6)))
			break;
	}
	writel(I2C_CMD_IDLE, i + I2C_CMD);
	writel(0x80, i + I2C_STATUS);
	zx_opt_begin(i);
	writel(I2C_CMD_READ, i + I2C_CMD);
	for (n = 0; readl(i + I2C_RX_STATE) & 2; n++) {
		usleep_range(50, 100);
		if ((readl(i + I2C_STATUS) & 0x0e) || n > 100)
			goto out;
	}
	ret = readl(i + I2C_DATA) & 0xff;
out:
	writel(I2C_CMD_IDLE, i + I2C_CMD);
	for (n = 0; (readl(i + I2C_STATUS) & BIT(6)) && n < 100; n++)
		usleep_range(50, 100);
	writel(0x80, i + I2C_STATUS);
	return ret;
}

/* The chip may renew a value between its two bytes: the high one must be the same before and after the low one. */
static int zx_opt_word(void __iomem *i, u8 reg, u16 *v)
{
	int try, hi = zx_opt_byte(i, reg), lo, again;

	for (try = 0; try < 4 && hi >= 0; try++, hi = again) {
		lo = zx_opt_byte(i, reg + 1);
		again = zx_opt_byte(i, reg);
		if (lo < 0 || again < 0)
			break;
		if (again == hi) {
			*v = hi << 8 | lo;
			return 0;
		}
	}
	return -EIO;
}

static int zx_opt_read(void)
{
	void __iomem *i = ioremap(I2C_BASE, 0x40);
	int k, ret = i ? 0 : -ENOMEM;

	for (k = 0; k < OPT_LIMITS && !zx_opt_known && !ret; k++)
		ret = zx_opt_word(i, 2 * k, &zx_opt_limits[k]);
	if (!ret)
		zx_opt_known = true;
	for (k = 0; k < OPT_VALUES && !ret; k++)
		ret = zx_opt_word(i, OPT_LIVE + 2 * k, &zx_opt_live[k]);
	if (i)
		iounmap(i);
	return ret;
}

/* The units of SFF-8472: 1/256 degree, 100 uV, 2 uA, 100 nW */
static int zx_opt_unit(int k, u16 v)
{
	return k == 0 ? (s16)v * 1000 / 256 : k == 2 ? v * 2 : v * 100;
}

static int zx_optics_show(struct seq_file *m, void *v)
{
	static const char * const name[OPT_VALUES] = { "temp_mc", "vcc_uv", "bias_ua", "tx_nw", "rx_nw" };
	const u16 *l;
	int k;

	mutex_lock(&zx_opt_mutex);
	if (zx_opt_ret == -EAGAIN || time_after(jiffies, zx_opt_at + HZ)) {
		zx_opt_ret = zx_opt_read();
		zx_opt_at = jiffies;
	}
	if (zx_opt_ret) {
		seq_printf(m, "error=%d\n", zx_opt_ret);
	} else {
		for (k = 0; k < OPT_VALUES; k++) {
			l = zx_opt_limits + 4 * k;	/* printed as: low alarm, low warning, high warning, high alarm */
			seq_printf(m, "%s=%d %d %d %d %d\n", name[k], zx_opt_unit(k, zx_opt_live[k]), zx_opt_unit(k, l[1]),
				   zx_opt_unit(k, l[3]), zx_opt_unit(k, l[2]), zx_opt_unit(k, l[0]));
		}
	}
	mutex_unlock(&zx_opt_mutex);
	return 0;
}

static struct device *zx_dev;
static struct zxe_pon_ops zx_eth_ops = { .rx = zx_pon_rx };

static int __init zx_init(void)
{
	struct of_phandle_args a = { .args_count = 3, .args = { 0, 30, 4 } };
	const char *missing;
	struct zx_pon *pon;
	int ret = -ENOMEM;

	zx_dev = root_device_register("zx279125-gpon");
	if (IS_ERR(zx_dev))
		return PTR_ERR(zx_dev);
	pon = kzalloc(sizeof(*pon), GFP_KERNEL);
	if (!pon)
		goto dev;
	pon->onu = kzalloc(sizeof(*pon->onu), GFP_KERNEL);
	pon->base = ioremap(0x92000000, 0x200000);
	pon->gpio = ioremap(GPIO_BASE, 0x40);
	if (!pon->onu || !pon->base || !pon->gpio)
		goto mem;
	pon->dev = zx_dev;
	spin_lock_init(&pon->lock);
	zx_omci_since = ktime_to_ms(ktime_get());
	ret = -EIO;
	if (!zx_laser_guard(pon)) {
		dev_err(zx_dev, "the laser is not safely off: not starting\n");
		goto mem;
	}
	ret = zxe_pon_repair();
	if (ret)
		goto mem;
	ret = -EIO;
	if (!zx_laser_guard(pon))	/* a repair resets the laser registers too */
		goto mem;
	if (linkinit) {
		ret = zx_link_init(zx_dev);
		if (ret)
			goto mem;
		ret = -EIO;
		if (!zx_laser_guard(pon))	/* the pins changed: look again */
			goto mem;
	}
	a.np = of_find_compatible_node(NULL, NULL, "arm,cortex-a9-gic");
	pon->irq = a.np ? irq_create_of_mapping(&a) : 0;
	of_node_put(a.np);
	ret = -ENXIO;
	if (!pon->irq)
		goto mem;
	mutex_lock(&zx_pon_mutex);
	memcpy(pon->sn, zx_sn, sizeof(pon->sn));
	pon->cfg.los_rerange_ticks = 30;
	pon->cfg.o5_ungranted_ticks = 1000;
	pon->cfg.o4_ranging_timeout_ticks = GPON_DWELL_TO1_TICKS;
	pon->cfg.omcc_tcont = 0;
	pon->cfg.data_tcont = 1;
	pon->cfg.trace = true;
	omci_onu_init(pon->onu, pon->sn, get_random_u8());
	if (!zx_identity(pon) || !zx_records(pon)) {
		mutex_unlock(&zx_pon_mutex);
		dev_err(zx_dev, "a name, version or login is too long, or too many router connections\n");
		ret = -EINVAL;
		goto mem;
	}
	missing = gpon_ploam_init(&pon->p, &zx_ops, &pon->cfg, pon, pon->sn);
	if (missing)
		dev_err(zx_dev, "the PLOAM core refused the shell: %s\n", missing);
	gpon_ploam_set_password(&pon->p, zx_pw);
	ret = missing ? -EINVAL : zx_mac_start(pon);
	if (!ret)
		ret = request_threaded_irq(pon->irq, NULL, zx_pon_irq, IRQF_ONESHOT, "zx279125-pon", pon);
	if (!ret) {
		zx_eth_ops.priv = pon;
		ret = zxe_pon_attach(&zx_eth_ops);
		if (ret)
			free_irq(pon->irq, pon);
	}
	if (ret) {
		mutex_unlock(&zx_pon_mutex);
		goto stop;
	}
	zx_pon = pon;
	mutex_unlock(&zx_pon_mutex);
	if (!proc_create_single("gpon", 0444, NULL, zx_gpon_show))
		dev_warn(zx_dev, "no /proc/gpon\n");
	if (!proc_create_single("gpon_optics", 0444, NULL, zx_optics_show))
		dev_warn(zx_dev, "no /proc/gpon_optics\n");
	/* only for root: the messages can hold the login */
	if (!proc_create_single("gpon_omci", 0400, NULL, zx_omci_list))
		dev_warn(zx_dev, "no /proc/gpon_omci\n");
	led_trigger_register_simple("gpon-reg", &zx_led_reg);
	led_trigger_register_simple("gpon-los", &zx_led_los);
	timer_setup(&pon->tick, zx_pon_tick, 0);
	mod_timer(&pon->tick, jiffies + msecs_to_jiffies(ZX_TICK_MS));
	atomic_notifier_chain_register(&panic_notifier_list, &zx_panic_nb);
	register_reboot_notifier(&zx_reboot_nb);
	/* only the GPON source: the others belong to blocks without a handler here */
	fld(pon, TOP_INT_MASK, TOP_INT_GPON, 0);
	dev_info(zx_dev, "GPON started, laser off%s\n", gpon_sn_is_set(pon->sn) ? "" : ", no serial number");
	return 0;
stop:
	wr(pon, MAC_INT_MASK, ~0u);
	fld(pon, MAC_RX_CFG, 3, 0);
mem:
	if (pon->gpio)
		iounmap(pon->gpio);
	if (pon->base)
		iounmap(pon->base);
	kfree(pon->onu);
	kfree(pon);
dev:
	root_device_unregister(zx_dev);
	return ret;
}

static void __exit zx_exit(void)
{
	struct zx_pon *pon = zx_pon;

	spin_lock_bh(&pon->lock);
	zx_laser_stop(pon, "module removed");
	spin_unlock_bh(&pon->lock);
	atomic_notifier_chain_unregister(&panic_notifier_list, &zx_panic_nb);
	unregister_reboot_notifier(&zx_reboot_nb);
	remove_proc_entry("gpon_omci", NULL);
	remove_proc_entry("gpon_optics", NULL);
	remove_proc_entry("gpon", NULL);
	mutex_lock(&zx_pon_mutex);
	zx_pon = NULL;
	mutex_unlock(&zx_pon_mutex);
	fld(pon, TOP_INT_MASK, TOP_INT_GPON, TOP_INT_GPON);
	wr(pon, MAC_INT_MASK, ~0u);
	free_irq(pon->irq, pon);
	zxe_pon_detach();
	timer_delete_sync(&pon->tick);
	led_trigger_unregister_simple(zx_led_reg);
	led_trigger_unregister_simple(zx_led_los);
	fld(pon, MAC_RX_CFG, 3, 0);
	fld(pon, MAC_OMCC, 1, 0);
	zx_set_hw_onu_id(pon, GPON_PLOAM_ONU_ID_BROADCAST);	/* nothing of this connection stays */
	zx_laser_guard(pon);
	iounmap(pon->gpio);
	iounmap(pon->base);
	kfree(pon->onu);
	kfree(pon);
	root_device_unregister(zx_dev);
}
module_init(zx_init);
module_exit(zx_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("ZX279125 GPON test, laser off by default");
