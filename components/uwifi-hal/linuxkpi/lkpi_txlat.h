/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * @file    lkpi_txlat.h
 * @brief   The transmit timeline: five timestamps per frame, one histogram per
 *          segment, so a throughput wall can be named instead of guessed.
 *
 * @design  A frame's journey through this port has five boundaries:
 *
 *            REQUEST    the bridge received the frame from the kernel tunnel
 *            PUSH       the driver's transmit queue handed it to the HCI layer
 *            SUBMIT     the bulk-out transfer carrying it was submitted
 *            URB_DONE   the host controller completed that transfer
 *            (REPORT)   the firmware's transmit report arrived (only for frames
 *                       that asked for per-frame status)
 *
 *          The record lives in the skb control block behind struct
 *          ieee80211_tx_info, which neither the driver nor the mac80211
 *          substitute writes.  It is stamped only while the diagnostic is
 *          enabled; with it off each mark is one predictable branch, so an
 *          A/B of "instrumentation cost" stays possible.
 *
 *          The histograms are log2-bucketed: bucket i covers [2^i, 2^(i+1)) ns,
 *          so a print's p50/p90 are the bucket's lower bound in microseconds -
 *          enough to tell 5 ms from 500 us, which is what the wall question is.
 *
 * @date    01.12.2026
 */

#ifndef LKPI_TXLAT_H
#define LKPI_TXLAT_H

#include <linux/types.h>
#include <linux/skbuff.h>
#include <net/mac80211.h>

/* the rate the printer emits at is a diagnostic decision, not a policy */

enum lkpi_txlat_stage {
	LKPI_TXLAT_REQUEST = 0,
	LKPI_TXLAT_TXENTER,	/* entered the port's transmit handoff */
	LKPI_TXLAT_ENQ,		/* about to hand the frame to the txq engine */
	LKPI_TXLAT_PUSH,
	LKPI_TXLAT_SUBMIT,
	LKPI_TXLAT_URB_DONE,
	LKPI_TXLAT_NSLOT
};

struct lkpi_txlat_slot {
	u64	t[LKPI_TXLAT_NSLOT];
	u32	magic;
	u32	pad;
};

#define	LKPI_TXLAT_MAGIC	0x54584c31u	/* "TXL1" */

/*
 * Where the record sits: immediately after struct ieee80211_tx_info.  The
 * bridge's per-frame cookie follows it (the bridge owns that offset); the
 * static assertion below keeps both inside the 192-byte control block.
 */
#define	LKPI_TXLAT_SLOT_OFFSET	(sizeof(struct ieee80211_tx_info))
#define	LKPI_TXLAT_SLOT_SIZE	(sizeof(struct lkpi_txlat_slot))

_Static_assert(LKPI_TXLAT_SLOT_OFFSET + LKPI_TXLAT_SLOT_SIZE <=
	sizeof(((struct sk_buff *)0)->cb),
	"the transmit timeline must fit in the skb control block");

/* the monotonic nanosecond clock the timeline uses (POSIX builds) */
u64 lkpi_txlat_now_ns(void);

/*
 * The calling thread's own CPU clock, or 0 where the host has none.  Paired
 * with now_ns() at two points it separates a slow statement (both advance)
 * from a thread that was not scheduled (wall advances, CPU does not).
 */
u64 lkpi_txlat_cpu_ns(void);

void	lkpi_txlat_enable(unsigned int on);
int	lkpi_txlat_enabled(void);
void	lkpi_txlat_mark(struct sk_buff *skb, enum lkpi_txlat_stage slot);
/* like mark(), but only for a frame that already carries a record: an
 * aggregated URB's copy buffer must not acquire one */
void	lkpi_txlat_mark_present(struct sk_buff *skb,
	    enum lkpi_txlat_stage slot);
void	lkpi_txlat_urb_done(struct sk_buff *skb);
void	lkpi_txlat_report(struct sk_buff *skb);
void	lkpi_txlat_finish(struct sk_buff *skb);
void	lkpi_txlat_note_agg(unsigned int frames);
void	lkpi_txlat_note_report_lost(unsigned int frames);
void	lkpi_txlat_print(void);
void	lkpi_txlat_reset(void);

#endif /* LKPI_TXLAT_H */