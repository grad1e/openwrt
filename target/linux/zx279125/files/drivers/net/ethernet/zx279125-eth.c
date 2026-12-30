// SPDX-License-Identifier: GPL-2.0-only
/*
 * ZTE ZX279125 Ethernet, one LAN port, bring-up version.
 *
 * Every register write follows the unit's own U-Boot. Names are guesses based
 * on that code and on the ZX279128S driver; writes without a name are copied.
 * Frames are copied to and from a fixed hardware buffer pool and polled by timer.
 */
#include <linux/bitfield.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/hrtimer.h>
#include <linux/if_vlan.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/of_mdio.h>
#include <linux/of_net.h>
#include <linux/of_reserved_mem.h>
#include <linux/phy.h>
#include <linux/delay.h>
#include <linux/platform_device.h>
#include <linux/rtnetlink.h>
#include <linux/rcupdate.h>

#include "zx279125-pon.h"

static bool tx;
module_param(tx, bool, 0644);
MODULE_PARM_DESC(tx, "allow sending (off: listen only)");
static int dump = 8;
module_param(dump, int, 0644);
MODULE_PARM_DESC(dump, "print the descriptors of the next N received frames");
static int pon_dump;
module_param(pon_dump, int, 0644);
MODULE_PARM_DESC(pon_dump, "the same for frames from the fibre");
static int lan_max = 64;
module_param(lan_max, int, 0644);
MODULE_PARM_DESC(lan_max, "frames that may wait for the LAN socket before frames from the fibre are held back (0: no limit)");
static uint lan_held;
module_param(lan_held, uint, 0444);
MODULE_PARM_DESC(lan_held, "how often frames from the fibre were held back");
static uint poll_us = 250;
module_param(poll_us, uint, 0644);
MODULE_PARM_DESC(poll_us, "time between two looks at the receive queues");

/*
 * Limits, measured with downloads at 150 to 220 Mbit/s. The provider sends short
 * bursts much faster than the LAN port. With the stock values (lan_q 0x80, in_max
 * 0x200) 1 to 2 percent of the frames were lost, and TCP slowed down.
 */
static uint lan_q = 0x800;	/* size of our LAN queue, not in frames: 0x80 holds 5 to 8 */
static uint lan_row = 16;	/* first of the 8 rows of our port in the table of the switch */
static uint in_max = 0x5ff;	/* received frames that may use buffers at the same time */
static int zxe_set_limit(const char *val, const struct kernel_param *kp);
static const struct kernel_param_ops limit_ops = { .set = zxe_set_limit, .get = param_get_uint };
module_param_cb(lan_q, &limit_ops, &lan_q, 0644);
MODULE_PARM_DESC(lan_q, "limit of the queue of the LAN socket in the switch");
module_param_cb(lan_row, &limit_ops, &lan_row, 0644);
MODULE_PARM_DESC(lan_row, "first table row of that queue");
module_param_cb(in_max, &limit_ops, &in_max, 0644);
MODULE_PARM_DESC(in_max, "limit for received frames that wait anywhere");

#define PORT		1		/* MAC behind the only LAN socket */
#define GLB_RESET	0x000000
#define  GLB_RUN	0xfeffffff	/* as the stock kernel; U-Boot keeps bit 0 (fibre side) in reset */
#define  GLB_MAC	0x40
#define GLB_CLK18	0x040018
#define GLB_PORT_CLK	0x04001c
#define CRM_RESET	0x94000008	/* another block: physical address */
#define  CRM_PON	BIT(3)
#define TM		0x140000
#define TM_MAC_LO	(TM + 0x0004)
#define TM_MAC_HI	(TM + 0x0008)
/* what goes to the CPU, names from the stock tm.ko */
#define TM_TRAP_IPPROTO	(TM + 0x0048)	/* two protocols */
#define TM_TRAP_ETHTYPE	(TM + 0x0050)	/* two types */
#define TM_TRAP_ETHTYPE2	(TM + 0x005c)	/* two more */
#define TM_BUF		(TM + 0x4000)	/* memory addresses of pool, table, rings */
#define QM		(TM + 0x14000)	/* queue setup, frame insert, RX release */
#define DMA		(TM + 0x24000)
#define  DMA_EN		0xf0000
/* queues 0-7 (LAN) count in the low half, queues 8-15 (fibre) in the high half */
#define DMA_RX_CNT(q)	(DMA + 0x100 + 4 * ((q) & 7))
#define UOPC		0x160000	/* output processor towards the fibre */
#define DOPC		0x170000	/* output processor for frames from the fibre */
#define BMU		(TM + 0x28000)
#define MAC(p)		(0x1c0000 + ((p) << 18))
#define  MAC_RXTX	0xc
#define  MAC_FD		BIT(11)
#define  MAC_100	BIT(14)
#define  MAC_MII	BIT(15)
#define PP_PORT		0x308000
#define PP_ON		0x304000
#define PP_BR		0x310000
#define PP_SQ		0x314000
#define PP_RESET	0x32c000
/*
 * Queue of the LAN socket in the switch, 16 bit counters. It drops what does not
 * fit (counted in PP_SQ + 0x534), and the CPU is faster than the cable.
 */
#define LAN_Q_IN	(PP_SQ + 0x578)
#define LAN_Q_OUT	(PP_SQ + 0x598)

/*
 * Layout of the reserved memory, the same as in the stock kernel. The chip also
 * keeps the send queues in the ring area: queues 0-15 are for the CPU, 16-28 for
 * the ports. U-Boot reserves nothing for them, and they end up in free memory.
 */
#define NBUF		2048
#define BUF_SHIFT	11
#define BUF_HEAD	16
#define TABLE_OFF	0x000000
#define AREA34_OFF	0x010000
#define POOL_OFF	0x110000
#define RING_OFF	0x590000
#define NQ		16
#define NQ_LAN		8
#define NQ_TX		13
#define RING_LEN	4096
#define MEM_SIZE	(RING_OFF + (NQ + NQ_TX) * RING_LEN * 16)

/* descriptor bits, from the stock pp_net_poll and omci_oam_tx */
#define D1_OMCI		BIT(31)
#define D1_PON_QUEUE(t, q)	((t) << 22 | (q) << 19)
#define D2_GEM		GENMASK(13, 2)
#define D3_FROM_PON	BIT(29)		/* received frames only */
#define OMCI_QUEUE	7
#define OMCI_BUF	64
#define W2_LAN		0x8002		/* out of the LAN socket */
#define W3_LAN		0x30000000
#define W2_PON		0x8000
#define W3_PON		0x10000000
/* frames that went into and out of the scheduler towards the fibre: 8 bit counters */
#define PON_Q_IN	(TM + 0x1c200)
#define PON_Q_OUT	(TM + 0x1c204)
#define PON_Q_LAST	(TM + 0x1c21c)	/* first word of the descriptor that left last */
#define  PON_Q_GOOD	0x2000		/* what we always write there */
#define PON_Q_STUCK	(2 * HZ)	/* open channel, frames waiting, none leaves */
/*
 * Frames that wait for the fibre, at most: about 50 ms at 200 Mbit/s. The LAN
 * needs the other buffers when the fibre stalls. Not a multiple of 256, so that
 * a full queue never looks empty to the 8 bit counters.
 */
#define PON_Q_MAX	900
#define PON_Q_NOISE	8
#define LAN_TAG_HOLD	(30 * HZ)	/* without a tagged frame for so long, an untagged one counts again */
#define PON_SENT	0x100090	/* frames that left the GPON MAC completely, OMCI too: 32 bits */

#define WIRE_ON		BIT(31)
#define WIRE_TCONT	GENMASK(28, 24)
#define WIRE_GEM	GENMASK(23, 12)
#define WIRE_VLAN	GENMASK(11, 0)

struct zxe {
	void __iomem *r, *mem;
	phys_addr_t pa;
	struct net_device *nd;
	struct napi_struct napi;
	struct hrtimer timer;
	spinlock_t lock;	/* frame insert and buffer allocation */
	bool ready;		/* the engine is set up completely */
	bool reopen;		/* a failed repair left the LAN port closed */
	u32 idx[NQ];
	u32 pon_rx, pon_drop;
	u32 wire;		/* the bridge, in one word so that readers need no lock */
	bool lan_tag;		/* the router on the LAN adds our VLAN tag itself: replies keep theirs */
	unsigned long lan_tag_seen;
	struct zxe_pon_data_stats st;
	void __iomem *crm;	/* main reset of the whole fibre block, NULL until needed */
	bool stuck;		/* broken queue towards the fibre: see zxe_pon_repair() */
	bool slow;		/* frames wait, none leaves */
	u32 q_in;		/* frames given to the fibre side, counted like PON_SENT */
	u32 q_out;		/* PON_SENT at the last look */
	unsigned long q_moved;
	u16 lan_base;		/* LAN_Q_IN - LAN_Q_OUT of the empty queue: not 0 */
	u16 lan_out;
	unsigned long lan_moved;
};

static struct zxe *zxe_dev;
static const struct zxe_pon_ops __rcu *zxe_pon;

static u32 rd(struct zxe *z, u32 o) { return readl(z->r + o); }
static void wr(struct zxe *z, u32 o, u32 v) { writel(v, z->r + o); }
static void rmw(struct zxe *z, u32 o, u32 clr, u32 set) { wr(z, o, (rd(z, o) & ~clr) | set); }

static void zxe_reset(struct zxe *z, u32 bits)
{
	rmw(z, GLB_RESET, bits, 0);
	udelay(100);
	wr(z, GLB_RESET, GLB_RUN);
}

static void zxe_set_mac(struct zxe *z)
{
	const u8 *a = z->nd->dev_addr;

	wr(z, TM_MAC_LO, a[2] << 24 | a[3] << 16 | a[4] << 8 | a[5]);
	wr(z, TM_MAC_HI, a[0] << 8 | a[1]);
}

/* The row number goes first; the write to +0x1c stores the row. */
static int zxe_queue_row(struct zxe *z, u32 row, u32 a, u32 b, u32 c, u32 d)
{
	u32 v;

	if (readl_poll_timeout(z->r + QM + 0x18, v, v & 1, 1, 1000)) {
		dev_err(z->nd->dev.parent, "queue table is busy at %#x\n", row);
		return -ETIMEDOUT;
	}
	wr(z, QM + 0x14, row);
	wr(z, QM + 0x28, d);
	wr(z, QM + 0x24, c);
	wr(z, QM + 0x20, b);
	wr(z, QM + 0x1c, a);
	return 0;
}

/*
 * Only our own port may get a long queue. The other ports have no socket, frames
 * for them never leave, and with a high limit they used up the shared space:
 * then our port got nothing any more until a reset.
 */
static int zxe_set_limits(struct zxe *z)
{
	u32 v, i, in = min(in_max, 0x7ffU);
	int ret;

	for (i = 0; i < 0x40; i++) {
		if (readl_poll_timeout(z->r + PP_SQ + 0x18, v, v & 1, 1, 1000)) {
			dev_err(z->nd->dev.parent, "port queue table is busy at %d\n", i);
			return -ETIMEDOUT;
		}
		wr(z, PP_SQ + 0x14, i | 0x800000);
		wr(z, PP_SQ + 0x20, 0);
		wr(z, PP_SQ + 0x1c, i >= lan_row && i < lan_row + 8 ? lan_q : 0x80);
	}
	for (i = 0; i < 0x80; i++) {
		ret = zxe_queue_row(z, 0x800000 | i, in << 12 | 0x20, 0, 0, 0);
		if (ret)
			return ret;
	}
	wr(z, QM + 0x40, max(in, 0x3ffU));
	return 0;
}

static int zxe_set_limit(const char *val, const struct kernel_param *kp)
{
	struct zxe *z = zxe_dev;
	unsigned int v;
	int ret = kstrtouint(val, 0, &v);

	if (ret)
		return ret;
	if (v > 0x800)
		return -ERANGE;
	*(unsigned int *)kp->arg = v;
	return z && z->ready ? zxe_set_limits(z) : 0;
}

/*
 * Only the main reset frees memory transfers that were cut off. A second start
 * without it left the buffer pool empty: no LAN until power off. It also resets
 * the GPON MAC, so the fibre driver must not run, and the laser stays dark.
 */
static int zxe_main_reset(struct zxe *z)
{
	u32 v;

	if (!z->crm)
		z->crm = devm_ioremap(z->nd->dev.parent, CRM_RESET, 4);
	if (!z->crm)
		return -ENOMEM;
	v = readl(z->crm);
	writel(v & ~CRM_PON, z->crm);
	msleep(10);
	writel(v | CRM_PON, z->crm);
	msleep(10);
	return 0;
}

static int zxe_hw_init(struct zxe *z)
{
	/* 0x05 in the masks: bit 0 fibre, bit 2 our LAN port (stock tm.ko), nothing for the ports without a socket */
	static const struct { u32 o, v; } br[] = {
		{ 0x004, 0x040200ff }, { 0x340, 0x05555505 }, { 0x344, 0x05 },
		{ 0x380, 0x3f }, { 0x63c, 0xaaaaaaaa }, { 0x1c0, 0xff },
		{ 0x1c4, 0x5555 }, { 0x188, 0xbf874 }, { 0x2c0, 0xff },
		{ 0x300, 0x0505 }, { 0x304, 0x05 },
		/*
		 * Multicast without a table entry: forward (upper byte) and flood
		 * (next byte), stock sw_multicast_en. With 0 all of it was dropped
		 * at our LAN port: no router advertisements, so no IPv6 without PPPoE.
		 * The low half has two bits per port: 1 lets IPv4 multicast out as
		 * well (ports 0 and 2), with 0 or 2 only IPv6 passed.
		 * The masks below say where it may go, one word per port: only our
		 * LAN port, as frames for the fibre go through the CPU.
		 */
		{ 0x2d4, 0x05050011 },
		{ 0x2d8, 0x04 }, { 0x2dc, 0x04 }, { 0x2e0, 0x04 }, { 0x2e4, 0x04 },
		{ 0x2e8, 0x04 }, { 0x2ec, 0x04 }, { 0x2f0, 0x04 }, { 0x2f4, 0x04 },
	};
	/* the stock classifier: broadcasts from the fibre allowed, longest frame 2000 bytes */
	static const struct { u32 o, v; } cla[] = {
		{ 0xc040, 0x1002 }, { 0xc044, 4 }, { 0xc048, 0x7d0 },
		{ 0x0058, 1 },		/* where OMCI goes */
		{ 0x14004, 0x1e }, { 0x14010, 0x10 },	/* limiter mode, CPU reserve */
		{ 0x14040, 0x3ff }, { 0x1400c, 0xfff }, { 0x14070, 0x1800 },
		{ 0x14074, 0x3fff0fff },	/* upper half 0 = everything towards the fibre is dropped */
		{ 0x1c000, 0x7f },		/* scheduler, as the stock tm.ko */
		/*
		 * How the queues towards the fibre are stored (tm.ko: ext_ddr_only).
		 * With 0, the reset value, the 4097th frame comes out as a random
		 * descriptor for a channel that has no time slots, and nothing
		 * leaves any more. With 1 nothing was lost in 4.5 million frames.
		 */
		{ 0x18004, 1 },
		/*
		 * Frames from the fibre: what to do with each packet class (2 bits
		 * each, 1 = CPU), then which classes to recognise: none at reset,
		 * and OMCI is one of the classes.
		 */
		{ 0x2c048, 0x05555555 }, { 0x2c04c, 0x01555551 },	/* 0x2c048 bits 11-10: ICMP inside PPPoE is lost unless 1 (stock: 0). RTP (27-26) and multicast (0x2c04c 13-12) 1 to be safe */
		{ 0x2c100, 0x6555 },	/* bits 15-14: TCP without data (SYN+ACK, ACK) is lost unless 1, as on the LAN side */
		{ 0x2c0f4, ~0 }, { 0x2c0f8, 0x001fffff },
	};
	/* the stock tm_sdk_init; what the switch gets from the fibre */
	static const struct { u32 o, v; } dopc[] = {
		{ 0x00c00000, 0x00010000 },
		{ 0x01400000, 0x00010000 },
		{ 0x00800000, 0x001ff000 },
		{ 0x00000000, 0x00007e00 },
	};
	static const struct { u32 o, v; } uopc[] = {
		{ 0x00c00000, 0x00010000 },
		{ 0x01400000, 0x00000000 },
		{ 0x00800000, 0x001ff000 },
		{ 0x00000000, 0x00007e00 },
	};
	static const u32 ram[] = { 0x1fffff, 0x0fffffff, 0x7ff, 0x3ffff };
	u32 v;
	int i, ret;

	z->ready = false;
	/* also the first time: on a normal start U-Boot has used the engine (its network upgrade check) */
	ret = zxe_main_reset(z);
	if (ret)
		return ret;
	z->slow = false;
	z->q_in = 0;
	z->q_out = 0;
	z->q_moved = jiffies;
	memset(z->idx, 0, sizeof(z->idx));
	zxe_reset(z, GLB_RUN);

	/* traffic manager: clear its internal memories, then the queue setup */
	for (i = 0; i < ARRAY_SIZE(ram); i++)
		wr(z, TM_BUF + 0x48 + 8 * i, ram[i]);
	for (i = 0; i < ARRAY_SIZE(ram); i++) {
		if (readl_poll_timeout(z->r + TM_BUF + 0x4c + 8 * i, v, v == ram[i], 10, 10000)) {
			dev_err(z->nd->dev.parent, "memory %d is not ready: %#x\n", i, v);
			return -ETIMEDOUT;
		}
	}
	/* limits per queue, as the stock red_initial: outgoing, incoming, buffers */
	for (i = 0; i < 0x109; i++) {
		ret = zxe_queue_row(z, i, i < 8 ? 0x7ff040 : i < 0x11 ? 0x200020 : i < 0x89 ? 0xc00020 : 0,
				    0, 0, 0);
		if (!ret && i < 0x100)
			ret = zxe_queue_row(z, 0x800000 | i, i < 0x80 ? 0x200020 : 0x200000, 0, 0, 0);
		if (!ret && i < 0x100)
			ret = zxe_queue_row(z, 0x1000000 | i, 0x20003fff, 0x807d0000, 0xd00fa03e, 7);
		if (ret)
			return ret;
	}
	wr(z, QM + 0x4c, 0);
	rmw(z, DMA, DMA_EN, DMA_EN);
	for (i = 0; i < ARRAY_SIZE(cla); i++)
		wr(z, TM + cla[i].o, cla[i].v);

	/* buffer pool: a table of free buffer numbers, big endian */
	wr(z, BMU, 0);
	wr(z, BMU + 0x50, 0);
	wr(z, BMU + 0x04, 0x0100c040);
	wr(z, BMU + 0x54, 0x3f);
	for (i = 0; i < NBUF; i++)
		__raw_writew((__force u16)cpu_to_be16(i), z->mem + TABLE_OFF + 2 * i);
	memset_io(z->mem + RING_OFF, 0, (NQ + NQ_TX) * RING_LEN * 16);
	wmb();
	wr(z, TM_BUF + 0x20, z->pa + POOL_OFF);
	wr(z, TM_BUF + 0x24, NBUF);
	wr(z, TM_BUF + 0x18, z->pa + TABLE_OFF);
	wr(z, BMU + 0x48, NBUF << 16);
	wr(z, BMU + 0x10, 0);
	wr(z, BMU, 1);
	wr(z, TM_BUF + 0x1c, z->pa + RING_OFF);
	wr(z, TM_BUF + 0x34, z->pa + AREA34_OFF);
	zxe_set_mac(z);

	/* packet processor: plain bridge */
	wr(z, PP_RESET + 0x08, ~0);
	udelay(1000);
	for (i = 0; i < 7; i++)
		wr(z, PP_PORT + 0x40 + 4 * i, 1);
	/*
	 * Let every known packet class through, as the stock firmware does.
	 * U-Boot sets only 0x01100200, and then TCP never reaches the CPU.
	 */
	wr(z, PP_PORT + 0x11c, ~0);
	wr(z, PP_PORT + 0x120, GENMASK(17, 0));
	/* TCP segments without data: send to the CPU (1), 0 at reset */
	rmw(z, PP_PORT + 0xf4 + 12 * PORT, GENMASK(15, 14), BIT(14));
	for (i = 0xd0; i < 0xf8; i += 8)
		rmw(z, PP_PORT + i, 0, 0x10000);
	for (i = 0; i < ARRAY_SIZE(br); i++)
		wr(z, PP_BR + br[i].o, br[i].v);
	ret = zxe_set_limits(z);
	if (ret)
		return ret;
	wr(z, PP_SQ + 0x80, 2);
	wr(z, PP_SQ + 0x44, 0x1000);
	wr(z, PP_SQ + 0x40, 0x1000);
	wr(z, PP_ON, 1);
	wr(z, PP_RESET + 0x50, 0);

	/* towards the fibre: flow 0 leaves frames as they are, short ones are padded to 32 bytes */
	for (i = 0; i < ARRAY_SIZE(uopc); i++) {
		if (readl_poll_timeout(z->r + UOPC + 0x18, v, v & 1, 1, 1000)) {
			dev_err(z->nd->dev.parent, "fibre output table is busy at %d\n", i);
			return -ETIMEDOUT;
		}
		wr(z, UOPC + 0x14, uopc[i].o);
		wr(z, UOPC + 0x20, 0);
		wr(z, UOPC + 0x1c, uopc[i].v);
	}
	wr(z, UOPC + 0x28, 0x41);
	for (i = 0; i < ARRAY_SIZE(dopc); i++) {
		if (readl_poll_timeout(z->r + DOPC + 0x18, v, v & 1, 1, 1000)) {
			dev_err(z->nd->dev.parent, "fibre input table is busy at %d\n", i);
			return -ETIMEDOUT;
		}
		wr(z, DOPC + 0x14, dopc[i].o);
		wr(z, DOPC + 0x20, 0);
		wr(z, DOPC + 0x1c, dopc[i].v);
	}

	wr(z, TM_TRAP_IPPROTO, IPPROTO_UDP);
	wr(z, TM_TRAP_IPPROTO + 4, IPPROTO_TCP);
	wr(z, TM_TRAP_ETHTYPE, ETH_P_IP);
	wr(z, TM_TRAP_ETHTYPE + 4, ETH_P_IPV6);
	/* without this the chip itself sends IPv6 TCP and UDP inside PPPoE to a channel that does not exist */
	wr(z, TM_TRAP_ETHTYPE2, ETH_P_PPP_SES);
	wr(z, GLB_CLK18, 0);
	wr(z, GLB_PORT_CLK, 0xf);
	udelay(1000);
	z->stuck = false;
	z->ready = true;
	return 0;
}

static void zxe_link(struct net_device *nd)
{
	struct zxe *z = netdev_priv(nd);
	struct phy_device *phy = nd->phydev;
	u32 m = MAC(PORT), c = 0x020e0880 & ~(MAC_MII | MAC_100 | MAC_FD);

	phy_print_status(phy);
	if (!phy->link) {
		rmw(z, m, MAC_RXTX, 0);
		return;
	}
	if (phy->speed != SPEED_1000)
		c |= MAC_MII;
	if (phy->speed == SPEED_100)
		c |= MAC_100;
	if (phy->duplex || phy->speed == SPEED_1000)
		c |= MAC_FD;
	zxe_reset(z, GLB_MAC);
	wr(z, m + 0x10, 0x80000001);
	wr(z, m + 0x60, 0x300000);
	wr(z, m + 0x4060, 0x021000c0);
	wr(z, m + 0x300, 0x1000);
	wr(z, m, c);
	wr(z, m, c | MAC_RXTX);
}

static int zxe_wait(struct zxe *z, u32 o, u32 busy)
{
	u32 v;

	return readl_poll_timeout_atomic(z->r + o, v, !(v & busy), 0, 100);
}

static void zxe_free_buf(struct zxe *z, u32 bp)
{
	if (zxe_wait(z, BMU + 0xc0, 8))
		z->nd->stats.rx_fifo_errors++;	/* the buffer is lost */
	else
		wr(z, BMU + 0x0c, bp);
}

static int zxe_alloc_buf(struct zxe *z)
{
	int i;
	u32 v;

	if (rd(z, BMU + 0x10))
		return -EBUSY;
	wr(z, BMU + 0x10, 1);
	for (i = 0; i < 50; i++) {
		if (!rd(z, BMU + 0x10)) {
			v = rd(z, BMU + 0x08);
			if (!(v & BIT(31)))
				return -ENOBUFS;
			wr(z, BMU + 0x10, 0);
			return v & 0xffff;
		}
		udelay(1);
	}
	return -ETIMEDOUT;
}

/* Hand a filled buffer to the hardware, which frees it once sent. w2 and w3 without buffer and length. */
static int zxe_insert_buf(struct zxe *z, u32 bp, u32 off, u32 len, u32 w1, u32 w2, u32 w3)
{
	wmb();
	if (zxe_wait(z, QM + 0x50, 1))
		return -EBUSY;
	wr(z, QM + 0x54, w3 | len << 17 | len << 6 | off);
	wr(z, QM + 0x58, w2 | bp << 16);
	wr(z, QM + 0x5c, w1);
	wr(z, QM + 0x60, 0x2000);
	wr(z, QM + 0x50, 1);
	if (w3 == W3_PON)
		z->q_in++;	/* the caller holds the lock */
	return 0;
}

static int zxe_insert(struct zxe *z, const u8 *data, u32 len, u32 w1, u32 w2, u32 w3)
{
	unsigned long flags;
	int bp, ret;

	spin_lock_irqsave(&z->lock, flags);
	bp = zxe_alloc_buf(z);
	if (bp < 0 || bp >= NBUF) {
		ret = bp < 0 ? bp : -EIO;
	} else {
		memcpy_toio(z->mem + POOL_OFF + (bp << BUF_SHIFT) + BUF_HEAD, data, len);
		ret = zxe_insert_buf(z, bp, BUF_HEAD, len, w1, w2, w3);
		if (ret)
			zxe_free_buf(z, bp);
	}
	spin_unlock_irqrestore(&z->lock, flags);
	return ret;
}

static void __iomem *zxe_frame(struct zxe *z, u32 bp, u32 off)
{
	return z->mem + POOL_OFF + (bp << BUF_SHIFT) + off;
}

static int zxe_forward(struct zxe *z, u32 bp, u32 off, u32 len, u32 w1, u32 w2, u32 w3)
{
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&z->lock, flags);
	ret = zxe_insert_buf(z, bp, off, len, w1, w2, w3);
	spin_unlock_irqrestore(&z->lock, flags);
	return ret;
}

/* Frames that wait. Below 0 when a frame left between the two looks, or after a reset of the MAC. */
static s32 zxe_pon_depth(struct zxe *z)
{
	return READ_ONCE(z->q_in) - rd(z, PON_SENT);
}

/* Start counting again from what the small counters of the scheduler say. */
static void zxe_pon_recount(struct zxe *z)
{
	unsigned long flags;

	spin_lock_irqsave(&z->lock, flags);
	z->q_in = rd(z, PON_SENT) + ((rd(z, PON_Q_IN) - rd(z, PON_Q_OUT)) & 0xff);
	spin_unlock_irqrestore(&z->lock, flags);
}

/*
 * At the start of a fast upload the chip throws some frames away. They never show up in PON_SENT and would
 * count as waiting for ever, up to PON_Q_MAX. The small counters of the scheduler know the true number, but
 * only modulo 256: take out the difference before it gets that big. A few frames may move between the reads.
 */
static void zxe_pon_correct(struct zxe *z)
{
	unsigned long flags;
	s8 off;

	spin_lock_irqsave(&z->lock, flags);
	off = zxe_pon_depth(z) - (rd(z, PON_Q_IN) - rd(z, PON_Q_OUT));
	if (off > PON_Q_NOISE || off < -PON_Q_NOISE)
		z->q_in -= off;
	spin_unlock_irqrestore(&z->lock, flags);
}

/* LAN to fibre. True: the hardware has the buffer now. */
static bool zxe_wire_up(struct zxe *z, u32 wire, const u8 *h, u32 bp, u32 off, u32 len)
{
	u16 vlan = FIELD_GET(WIRE_VLAN, wire), proto = get_unaligned_be16(h + 12);
	void __iomem *p = zxe_frame(z, bp, off);
	u32 bytes = len;

	if (z->stuck || z->slow || zxe_pon_depth(z) >= PON_Q_MAX)
		goto drop;
	if (vlan && proto == ETH_P_8021Q) {
		/* a router that adds the tag itself */
		if ((get_unaligned_be16(h + 14) & VLAN_VID_MASK) != vlan)
			goto drop;
		z->lan_tag = true;
		z->lan_tag_seen = jiffies;
	} else if (vlan) {
		u8 n[16];

		/* such a router also sends untagged frames now and then: they are not for this VLAN */
		if (z->lan_tag && time_before(jiffies, z->lan_tag_seen + LAN_TAG_HOLD))
			goto drop;
		z->lan_tag = false;
		if (off < VLAN_HLEN || len + VLAN_HLEN > 0x7ff)
			goto drop;
		memcpy(n, h, 12);
		put_unaligned_be16(ETH_P_8021Q, n + 12);
		put_unaligned_be16(vlan, n + 14);
		memcpy_toio(p - VLAN_HLEN, n, 16);
		off -= VLAN_HLEN;
		len += VLAN_HLEN;
	}
	if (zxe_forward(z, bp, off, len, D1_PON_QUEUE(FIELD_GET(WIRE_TCONT, wire), 0),
			W2_PON | FIELD_PREP(D2_GEM, FIELD_GET(WIRE_GEM, wire)), W3_PON))
		goto drop;
	z->st.up++;
	z->st.up_bytes += bytes;
	return true;
drop:
	z->st.up_drop++;
	return false;
}

static void zxe_wire_other(struct zxe *z, u16 vid)
{
	int i;

	z->st.other++;
	for (i = 0; i < ZXE_VLANS; i++) {
		if (!z->st.seen[i])
			z->st.vid[i] = vid;
		if (z->st.vid[i] == vid) {
			z->st.seen[i]++;
			return;
		}
	}
}

/* Fibre to LAN, never to Linux: the provider does not reach the ONU itself. */
static bool zxe_wire_down(struct zxe *z, u32 bp, u32 off, u32 len)
{
	u32 wire = READ_ONCE(z->wire);
	u16 vlan = FIELD_GET(WIRE_VLAN, wire), vid = 0xffff;
	void __iomem *p = zxe_frame(z, bp, off);
	u8 h[16];

	if (!(wire & WIRE_ON) || bp >= NBUF || len < ETH_HLEN + VLAN_HLEN || off + len > (1 << BUF_SHIFT))
		goto drop;
	memcpy_fromio(h, p, sizeof(h));
	if (get_unaligned_be16(h + 12) == ETH_P_8021Q)
		vid = get_unaligned_be16(h + 14) & VLAN_VID_MASK;
	if (vlan && vid != vlan) {
		zxe_wire_other(z, vid);
		return false;
	}
	if (vlan && !z->lan_tag) {
		if (off + VLAN_HLEN > 0x3f)
			goto drop;
		memcpy_toio(p + VLAN_HLEN, h, 12);
		off += VLAN_HLEN;
		len -= VLAN_HLEN;
	}
	if (len < ETH_ZLEN) {
		memset_io(zxe_frame(z, bp, off + len), 0, ETH_ZLEN - len);
		len = ETH_ZLEN;
	}
	if (!tx || !netif_carrier_ok(z->nd) || zxe_forward(z, bp, off, len, 0, W2_LAN, W3_LAN))
		goto drop;
	z->st.down++;
	z->st.down_bytes += len;
	return true;
drop:
	z->st.down_drop++;
	return false;
}

/* True: the hardware has the buffer now. */
static bool zxe_rx_pon(struct zxe *z, const u32 *w, u32 bp, u32 off, u32 len)
{
	const struct zxe_pon_ops *ops;
	u8 msg[OMCI_BUF];

	z->pon_rx++;
	if (!(w[1] & D1_OMCI))
		return zxe_wire_down(z, bp, off, len);
	rcu_read_lock();
	ops = rcu_dereference(zxe_pon);
	if (ops && bp < NBUF && len <= sizeof(msg)) {
		memcpy_fromio(msg, z->mem + POOL_OFF + (bp << BUF_SHIFT) + off, len);
		ops->rx(ops->priv, true, FIELD_GET(D2_GEM, w[2]), msg, len);
	} else {
		z->pon_drop++;
	}
	rcu_read_unlock();
	return false;
}

/* The bridge above eth0 may have a MAC address of its own: the web page and SSH answer on that one. */
static bool zxe_for_bridge(struct zxe *z, const u8 *h)
{
	struct net_device *br;
	bool ret;

	rcu_read_lock();
	br = netdev_master_upper_dev_get_rcu(z->nd);
	ret = br && ether_addr_equal_unaligned(h, br->dev_addr);
	rcu_read_unlock();
	return ret;
}

static bool zxe_rx_one(struct zxe *z, int q)
{
	struct net_device *nd = z->nd;
	void __iomem *d = z->mem + RING_OFF + (q * RING_LEN + z->idx[q]) * 16;
	u32 w[4], bp, len, off;
	struct sk_buff *skb;
	bool gone = false;
	int i;

	for (i = 0; i < 100; i++) {	/* the counter may be ahead of the memory */
		w[3] = __raw_readl(d + 12);
		if (w[3])
			break;
		udelay(1);
	}
	rmb();
	for (i = 0; i < 3; i++)
		w[i] = __raw_readl(d + 4 * i);
	z->idx[q] = (z->idx[q] + 1) % RING_LEN;
	bp = (w[2] >> 16) & 0x3fff;
	off = w[3] & 0x3f;
	len = (w[3] >> 6) & 0x7ff;
	if (w[3] & D3_FROM_PON ? pon_dump > 0 : dump > 0) {
		if (w[3] & D3_FROM_PON)
			pon_dump--;
		else
			dump--;
		netdev_info(nd, "rx q%d %08x %08x %08x %08x len %u proto %04x\n", q,
			    w[0], w[1], w[2], w[3], len, bp < NBUF ?
			    be16_to_cpu((__force __be16)__raw_readw(z->mem + POOL_OFF + (bp << BUF_SHIFT) + off + 12)) : 0);
	}

	if (w[3] & D3_FROM_PON)
		gone = zxe_rx_pon(z, w, bp, off, len);
	else if (!w[3] || bp >= NBUF || len < ETH_HLEN || off + len > (1 << BUF_SHIFT)) {
		nd->stats.rx_errors++;
	} else {
		u32 wire = READ_ONCE(z->wire);
		bool up = false;
		u8 h[16];

		if (wire & WIRE_ON) {
			memcpy_fromio(h, zxe_frame(z, bp, off), sizeof(h));
			up = !ether_addr_equal_unaligned(h, nd->dev_addr) && !is_link_local_ether_addr(h) &&
			     !zxe_for_bridge(z, h);
		}
		if (up && !is_multicast_ether_addr(h)) {
			gone = zxe_wire_up(z, wire, h, bp, off, len);
			goto release;
		}
		skb = napi_alloc_skb(&z->napi, len);
		if (skb) {
			memcpy_fromio(skb_put(skb, len), zxe_frame(z, bp, off), len);
			skb->protocol = eth_type_trans(skb, nd);
			nd->stats.rx_packets++;
			nd->stats.rx_bytes += len;
			napi_gro_receive(&z->napi, skb);
		} else {
			nd->stats.rx_dropped++;
		}
		if (up)
			gone = zxe_wire_up(z, wire, h, bp, off, len);
	}
release:
	__raw_writel(0, d + 12);
	wmb();
	if (zxe_wait(z, QM + 0x64, 1)) {
		nd->stats.rx_over_errors++;
	} else {
		wr(z, QM + 0x68, ((w[1] >> 16) & 7) | ((w[2] >> 15) & 1) << 3 | 1 << 4 |
		   (w[3] & D3_FROM_PON ? 0x4000 | 1 << 3 : 0));
		wr(z, QM + 0x64, 1);
	}
	if (w[3] && bp < NBUF && !gone)
		zxe_free_buf(z, bp);
	return true;
}

/*
 * Runs after every look at the receive queues. A random descriptor never leaves, only zxe_pon_repair() helps.
 * One that the chip wrote for a frame of its own also looks strange, but nothing gets stuck behind it.
 * Waiting frames alone can also mean that the provider gives no time slots: then
 * new frames are dropped until the queue moves again.
 */
static void zxe_pon_watch(struct zxe *z)
{
	u32 out = rd(z, PON_SENT), last = rd(z, PON_Q_LAST);
	s32 depth = zxe_pon_depth(z);
	bool slow;

	if (z->stuck)
		return;
	if (depth < 0)
		zxe_pon_recount(z);
	else
		zxe_pon_correct(z);
	if (out != z->q_out || depth <= 0 || !(READ_ONCE(z->wire) & WIRE_ON)) {
		z->q_out = out;
		z->q_moved = jiffies;
	} else if (time_after(jiffies, z->q_moved + PON_Q_STUCK) && rd(z, PON_Q_IN) == rd(z, PON_Q_OUT)) {
		/* nothing waits: the chip threw frames away, for example when the provider closed the channel */
		zxe_pon_recount(z);
		z->q_moved = jiffies;
	}
	slow = time_after(jiffies, z->q_moved + PON_Q_STUCK);
	if (slow && !z->slow)
		netdev_warn(z->nd, "frames wait for the fibre, but none leaves\n");
	z->slow = slow;
	if (slow && last && last != PON_Q_GOOD) {
		z->stuck = true;
		z->st.stuck++;
		netdev_err(z->nd, "the queue towards the fibre is broken (in %#x out %#x last %#x): load the fibre driver again\n",
			   rd(z, PON_Q_IN), rd(z, PON_Q_OUT), last);
	}
}

/* How many more frames the queue of the LAN socket takes. */
static int zxe_lan_room(struct zxe *z)
{
	int max = READ_ONCE(lan_max);
	u16 out, diff;
	s16 depth;

	if (max <= 0 || !netif_carrier_ok(z->nd))
		return INT_MAX;
	out = rd(z, LAN_Q_OUT);		/* first, so that the depth is never too small */
	diff = rd(z, LAN_Q_IN) - out;
	depth = diff - z->lan_base;
	if (out != z->lan_out) {
		z->lan_out = out;
		z->lan_moved = jiffies;
	}
	/* below empty, or nothing has left for a while: this is the empty queue */
	if (depth < 0 || (depth && time_after(jiffies, z->lan_moved + 2))) {
		z->lan_base = diff;
		depth = 0;
	}
	return max - depth;
}

static int zxe_poll(struct napi_struct *napi, int budget)
{
	struct zxe *z = container_of(napi, struct zxe, napi);
	int q, done = 0, room = zxe_lan_room(z);
	bool held = false;
	u32 c[NQ_LAN];

	for (q = 0; q < NQ_LAN; q++)
		c[q] = rd(z, DMA_RX_CNT(q));
	for (q = NQ - 1; q >= 0 && done < budget; q--) {
		int n = q < NQ_LAN ? c[q] & 0xffff : c[q - NQ_LAN] >> 16;

		for (; n > 0 && done < budget; n--, done++) {
			if (q >= NQ_LAN && room-- <= 0) {
				room = zxe_lan_room(z) - 1;
				if (room < 0) {	/* they wait in the receive queue */
					held = true;
					break;
				}
			}
			zxe_rx_one(z, q);
		}
	}
	if (held)
		lan_held++;
	zxe_pon_watch(z);
	if (done < budget && napi_complete_done(napi, done))
		hrtimer_start(&z->timer, us_to_ktime(clamp(READ_ONCE(poll_us), 50U, 1000U)), HRTIMER_MODE_REL_SOFT);
	return done;
}

static enum hrtimer_restart zxe_timer(struct hrtimer *t)
{
	napi_schedule(&container_of(t, struct zxe, timer)->napi);
	return HRTIMER_NORESTART;
}

/* The descriptor that left last is not one of ours. */
static bool zxe_pon_odd(struct zxe *z)
{
	u32 last = rd(z, PON_Q_LAST);

	return last && last != PON_Q_GOOD;
}

/*
 * After a jam: start the packet engine again. This also resets the GPON MAC, so
 * the fibre driver calls it before it sets up anything there, with the laser off.
 */
int zxe_pon_repair(void)
{
	struct net_device *nd;
	int ret = 0;

	if (!zxe_dev)
		return -ENODEV;
	rtnl_lock();
	/*
	 * Not ready: the last repair failed, or eth0 was never up. Odd: maybe a jam that
	 * nobody has noticed yet, because no frames wait.
	 */
	if ((!zxe_dev->ready || zxe_dev->stuck || zxe_pon_odd(zxe_dev)) && !rcu_access_pointer(zxe_pon)) {
		bool up;

		nd = zxe_dev->nd;
		up = netif_running(nd) || zxe_dev->reopen;
		netdev_info(nd, "starting the packet engine again\n");
		if (netif_running(nd))
			dev_close(nd);
		msleep(20);	/* let running transfers finish */
		ret = zxe_hw_init(zxe_dev);
		if (up && !ret)
			ret = dev_open(nd, NULL);
		zxe_dev->reopen = up && ret;
	}
	rtnl_unlock();
	return ret;
}
EXPORT_SYMBOL_GPL(zxe_pon_repair);

int zxe_pon_attach(const struct zxe_pon_ops *ops)
{
	if (!zxe_dev || !zxe_dev->ready)
		return -ENODEV;
	if (cmpxchg((const struct zxe_pon_ops __force **)&zxe_pon, NULL, ops))
		return -EBUSY;
	zxe_pon_recount(zxe_dev);	/* the fibre driver may have cleared PON_SENT */
	return 0;
}
EXPORT_SYMBOL_GPL(zxe_pon_attach);

void zxe_pon_detach(void)
{
	zxe_pon_data_off();
	RCU_INIT_POINTER(zxe_pon, NULL);
	synchronize_rcu();
	if (zxe_dev)
		zxe_dev->lan_tag = false;	/* the next settings may have another VLAN */
}
EXPORT_SYMBOL_GPL(zxe_pon_detach);

void zxe_pon_counts(u32 *rx, u32 *drop)
{
	*rx = zxe_dev ? READ_ONCE(zxe_dev->pon_rx) : 0;
	*drop = zxe_dev ? READ_ONCE(zxe_dev->pon_drop) : 0;
}
EXPORT_SYMBOL_GPL(zxe_pon_counts);

int zxe_pon_omci_tx(const u8 *data, unsigned int len, u16 gem, unsigned int tcont)
{
	if (!zxe_dev || !zxe_dev->ready)
		return -ENODEV;
	if (!len || len > OMCI_BUF || gem > 0xfff || tcont)
		return -EINVAL;
	if (zxe_dev->stuck)
		return -EIO;
	return zxe_insert(zxe_dev, data, len, D1_OMCI | D1_PON_QUEUE(tcont, OMCI_QUEUE),
			  W2_PON | FIELD_PREP(D2_GEM, gem), W3_PON);
}
EXPORT_SYMBOL_GPL(zxe_pon_omci_tx);

void zxe_pon_data_on(u16 gem, unsigned int tcont, u16 vlan)
{
	if (zxe_dev && zxe_dev->ready)
		WRITE_ONCE(zxe_dev->wire, WIRE_ON | FIELD_PREP(WIRE_TCONT, tcont) | FIELD_PREP(WIRE_GEM, gem) |
			   FIELD_PREP(WIRE_VLAN, vlan));
}
EXPORT_SYMBOL_GPL(zxe_pon_data_on);

void zxe_pon_data_off(void)
{
	if (zxe_dev)
		WRITE_ONCE(zxe_dev->wire, 0);
}
EXPORT_SYMBOL_GPL(zxe_pon_data_off);

void zxe_pon_data_get(struct zxe_pon_data_stats *st)
{
	memset(st, 0, sizeof(*st));
	if (!zxe_dev || !zxe_dev->ready)
		return;
	local_bh_disable();	/* the byte counts are two words each */
	*st = zxe_dev->st;
	local_bh_enable();
	st->depth = max(zxe_pon_depth(zxe_dev), 0);
	st->stuck_now = zxe_dev->stuck;
}
EXPORT_SYMBOL_GPL(zxe_pon_data_get);

static netdev_tx_t zxe_xmit(struct sk_buff *skb, struct net_device *nd)
{
	struct zxe *z = netdev_priv(nd);
	u32 len;

	if (skb_put_padto(skb, ETH_ZLEN)) {	/* frees the frame on failure */
		nd->stats.tx_dropped++;
		return NETDEV_TX_OK;
	}
	len = skb->len;
	if (!tx || len + BUF_HEAD > (1 << BUF_SHIFT) || len > 0x7ff)
		goto drop;
	if (!zxe_insert(z, skb->data, len, 0, W2_LAN, W3_LAN)) {
		nd->stats.tx_packets++;
		nd->stats.tx_bytes += len;
		dev_consume_skb_any(skb);
		return NETDEV_TX_OK;
	}
	nd->stats.tx_errors++;
drop:
	nd->stats.tx_dropped++;
	dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;
}

static int zxe_open(struct net_device *nd)
{
	struct zxe *z = netdev_priv(nd);
	int ret;

	if (!z->ready) {
		ret = zxe_hw_init(z);
		if (ret)
			return ret;
	}
	napi_enable(&z->napi);
	hrtimer_start(&z->timer, ms_to_ktime(1), HRTIMER_MODE_REL_SOFT);
	phy_start(nd->phydev);
	netif_start_queue(nd);
	netdev_info(nd, "sending is %s\n", tx ? "on" : "off, listen only");
	return 0;
}

static int zxe_stop(struct net_device *nd)
{
	struct zxe *z = netdev_priv(nd);

	netif_stop_queue(nd);
	phy_stop(nd->phydev);
	rmw(z, MAC(PORT), MAC_RXTX, 0);
	napi_disable(&z->napi);
	hrtimer_cancel(&z->timer);
	return 0;
}

static int zxe_mac_addr(struct net_device *nd, void *p)
{
	struct zxe *z = netdev_priv(nd);
	int ret = eth_mac_addr(nd, p);

	if (!ret && z->ready)
		zxe_set_mac(z);
	return ret;
}

/* the LAN speed for the status page */
static const struct ethtool_ops zxe_ethtool_ops = {
	.get_link = ethtool_op_get_link,
	.get_link_ksettings = phy_ethtool_get_link_ksettings,
};

static const struct net_device_ops zxe_ops = {
	.ndo_open = zxe_open,
	.ndo_stop = zxe_stop,
	.ndo_start_xmit = zxe_xmit,
	.ndo_set_mac_address = zxe_mac_addr,
	.ndo_validate_addr = eth_validate_addr,
	.ndo_eth_ioctl = phy_do_ioctl_running,
};

static int zxe_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct net_device *nd;
	struct resource mem;
	struct zxe *z;
	int ret;

	nd = devm_alloc_etherdev(dev, sizeof(*z));
	if (!nd)
		return -ENOMEM;
	z = netdev_priv(nd);
	z->nd = nd;
	spin_lock_init(&z->lock);
	SET_NETDEV_DEV(nd, dev);
	platform_set_drvdata(pdev, nd);
	z->r = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(z->r))
		return PTR_ERR(z->r);
	ret = of_reserved_mem_region_to_resource(dev->of_node, 0, &mem);
	if (ret)
		return dev_err_probe(dev, ret, "no reserved memory\n");
	if (resource_size(&mem) < MEM_SIZE)
		return dev_err_probe(dev, -EINVAL, "reserved memory is too small\n");
	z->pa = mem.start;
	z->mem = devm_ioremap_wc(dev, mem.start, MEM_SIZE);
	if (!z->mem)
		return -ENOMEM;

	ret = zxe_main_reset(z);	/* nothing U-Boot started may still write to memory */
	if (ret)
		return ret;
	if (of_get_ethdev_address(dev->of_node, nd))
		eth_hw_addr_random(nd);
	nd->netdev_ops = &zxe_ops;
	nd->ethtool_ops = &zxe_ethtool_ops;
	nd->max_mtu = ETH_DATA_LEN;
	netif_napi_add(nd, &z->napi, zxe_poll);
	hrtimer_setup(&z->timer, zxe_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL_SOFT);
	if (!of_phy_get_and_connect(nd, dev->of_node, zxe_link))
		return dev_err_probe(dev, -EPROBE_DEFER, "no PHY yet\n");
	phy_attached_info(nd->phydev);
	ret = register_netdev(nd);
	if (ret)
		phy_disconnect(nd->phydev);
	else
		zxe_dev = z;
	return ret;
}

static const struct of_device_id zxe_of[] = {
	{ .compatible = "zte,zx279125-eth" },
	{ }
};
MODULE_DEVICE_TABLE(of, zxe_of);

static struct platform_driver zxe_driver = {
	.probe = zxe_probe,
	.driver = {
		.name = "zx279125-eth",
		.of_match_table = zxe_of,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(zxe_driver);

MODULE_DESCRIPTION("ZTE ZX279125 Ethernet driver (bring-up)");
MODULE_LICENSE("GPL");
