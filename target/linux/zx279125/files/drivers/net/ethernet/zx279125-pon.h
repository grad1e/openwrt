/* SPDX-License-Identifier: GPL-2.0-only */
/* Between the ZX279125 Ethernet driver (owner of the packet engine) and the GPON driver. */
#ifndef ZX279125_PON_H
#define ZX279125_PON_H
#include <linux/types.h>

/* Called in softirq context for each frame from the fibre. Runs under rcu_read_lock. */
typedef void (*zxe_pon_rx_t)(void *priv, bool omci, u16 gem, const u8 *data, unsigned int len);

struct zxe_pon_ops {
	zxe_pon_rx_t rx;
	void *priv;
};

int zxe_pon_repair(void);	/* first of all, with the laser off: resets the GPON MAC if the queue is broken */
int zxe_pon_attach(const struct zxe_pon_ops *ops);
void zxe_pon_detach(void);
/* frames from the fibre that reached Linux, and how many of them nobody took */
void zxe_pon_counts(u32 *rx, u32 *drop);
/* One OMCI message for the fibre. The hardware sends it when the provider gives a time slot. */
int zxe_pon_omci_tx(const u8 *data, unsigned int len, u16 gem, unsigned int tcont);

/*
 * The bridge between the LAN socket and the provider's data channel. Frames keep their
 * hardware buffer, only the VLAN tag is added or removed. gem and tcont: upstream channel.
 */
void zxe_pon_data_on(u16 gem, unsigned int tcont, u16 vlan);	/* vlan 0: frames pass unchanged */
void zxe_pon_data_off(void);

#define ZXE_VLANS	8
struct zxe_pon_data_stats {
	u32 up, up_drop, down, down_drop, other;
	u32 depth;			/* frames that wait for the fibre */
	u32 stuck;			/* times nothing left any more; loading the fibre driver again repairs it */
	bool stuck_now;
	u16 vid[ZXE_VLANS];		/* VLANs seen from the fibre that are not ours, 0xffff = no tag */
	u32 seen[ZXE_VLANS];
	u64 up_bytes, down_bytes;	/* frames as on the LAN, without our VLAN tag */
};
void zxe_pon_data_get(struct zxe_pon_data_stats *st);
#endif
