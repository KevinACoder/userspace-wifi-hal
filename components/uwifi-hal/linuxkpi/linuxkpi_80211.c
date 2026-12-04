/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * @file    linuxkpi_80211.c
 * @brief   The mac80211 substitute body: the effective closure of the mac80211
 *          calls the extracted driver was written against, implemented on this
 *          project's objects and handed to the net80211 bridge.
 *
 * @design ports & adapters (the same pattern as the USB engine). The driver is
 *         the consumer of the mac80211 face (include/net/mac80211.h is the
 *         contract, unmodified); this file is the adapter-neutral body behind
 *         that face, and the bridge is the adapter that speaks net80211. The
 *         division of labour is the design's central rule: MLME - scanning
 *         state, association state, key policy, node management - belongs to
 *         net80211 and is NOT re-implemented here; this file only carries the
 *         objects mac80211 owns (the hw descriptor, the vif and sta arrays with
 *         their driver-private areas, the channel descriptor, the queue state)
 *         and routes every event to the bridge through linuxkpi_80211.h.
 *         What the function bodies do is decided by what the driver does with
 *         them, not by mac80211's full semantics: the call surface is the
 *         closure extracted from the driver's own unresolved symbols (23
 *         functions), and each one names the driver call site it serves. The
 *         Linux side of that closure - what the real mac80211 does for these
 *         calls - is the semantics reference (the kernel's net/mac80211 tree), consulted
 *         behaviour, never copied: no bytes of it are used, and no MLME logic
 *         moves in here.
 *
 * Object lifetimes: alloc_hw allocates the hw context (this file's struct), the
 * public hw at its front and the driver-private area behind it, all in one
 * zeroed block; vif and sta objects are allocated here too because their
 * sizes are the driver's (hw->vif_data_size / hw->sta_data_size, set by the
 * driver before register). The bridge owns none of these and frees none of
 * them; it drives them through the helpers in linuxkpi_80211.h.
 *
 * Reference for the shape: the previous line's linuxkpi_80211.c was consulted
 * only for its call inventory (the reference-rewrite rule); this file's bodies
 * are written against the driver's use sites, cited inline.
 * @date    08.10.2026
 */

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "linuxkpi_core.h"
#include <linux/etherdevice.h>
#include <linux/if_ether.h>
#include <net/mac80211.h>
#include <net/cfg80211.h>

#include "linuxkpi_80211.h"
#include <stdio.h>
#include "lkpi_txlat.h"
#include "linuxkpi_txq.h"
#include "lkpi_census.h"
#include "lkpi_tcp_trace.h"

/* ------------------------------------------------------------------ */
/* compile-time contracts                                              */
/* ------------------------------------------------------------------ */

/*
 * The control block is the driver's only place to keep a tx_info/rx_status:
 * both casts go through `skb->cb`, and a block smaller than either would let a
 * memset of the structure wipe payload behind it. The 48-byte Linux cb caused
 * exactly that on this project's board once; the pool's 192-byte cb is the
 * contract and this is where it is checked against the structures it must hold.
 */
_Static_assert(sizeof(struct ieee80211_tx_info) <=
    sizeof(((struct sk_buff *)0)->cb),
    "the transmit status block does not fit the control block");
_Static_assert(sizeof(struct ieee80211_rx_status) <=
    sizeof(((struct sk_buff *)0)->cb),
    "the receive status block does not fit the control block");

/* ------------------------------------------------------------------ */
/* storage                                                             */
/* ------------------------------------------------------------------ */

#ifndef CONFIG_LKPI80211_MAX_VIFS
#define CONFIG_LKPI80211_MAX_VIFS	4
#endif
#ifndef CONFIG_LKPI80211_MAX_STAS
#define CONFIG_LKPI80211_MAX_STAS	8
#endif
/* the deferred receive queue's depth: a burst the driver hands up between two
 * deliveries of the receive worker; beyond it the oldest frame is dropped and
 * counted (mac80211's own queue grows instead, but a fixed ring keeps the
 * port's memory accounting honest) */
#ifndef CONFIG_LKPI80211_RXQ_DEPTH
#define CONFIG_LKPI80211_RXQ_DEPTH	32
#endif

/* the last interface the transmit path ran on, so the board's ledger can ask
 * about the transmit gate without carrying the hw pointer through the seam */
static struct lkpi80211_hw_ctx *lkpi_tx_ctx;

/* the deferred-receive worker (body below ieee80211_rx_irqsafe): the hw
 * allocator arms it before any driver can hand a frame up */
static void lkpi80211_rx_work(struct work_struct *w);

/* the scan completion's deferred forward to the bridge (body beside
 * ieee80211_scan_completed, which queues it) */
static void lkpi80211_scan_complete_work(struct work_struct *w);

/* the queue wake's deferred delivery to the port (body in the queue family;
 * ieee80211_wake_queues queues it) */
static void lkpi80211_tx_wake_work(struct work_struct *w);
static void lkpi80211_tx_kick_work(struct work_struct *w);
static void lkpi80211_tx_probe_dump(void);

/*
 * The hw context this file owns. `hw` is first so a pointer to the context and
 * a pointer to the public descriptor are the same address (the driver only ever
 * sees the public one); the driver-private area follows the whole structure, so
 * hw->priv points just past the context.
 */
struct lkpi80211_hw_ctx {
	struct ieee80211_hw	hw;
	struct wiphy		wiphy;		/* embedded: no separate lifetime */
	const struct ieee80211_ops *ops;
	struct device		*bus_dev;	/* the bus device behind the wiphy */
	struct ieee80211_channel chan;		/* the current channel descriptor */
	struct ieee80211_chanctx_conf chanctx;	/* the emulated context */
	/*
	 * The driver-private tail that record ends with (drv_priv[]): the
	 * interface reserves hw->chanctx_data_size bytes behind every channel
	 * context and a driver stores its own handle there - the AC 7260 keeps
	 * its PHY-context id in those two bytes (mvm/mac80211.c:4987 reads
	 * `(u16 *)ctx->drv_priv`).  The record above is a fixed member, so its
	 * flexible array has no storage of its own; this array is that storage,
	 * and the size a driver declares is checked against it before the
	 * driver is told about the context.
	 */
	u8 chanctx_priv[64];
	struct ieee80211_vif	*vifs[CONFIG_LKPI80211_MAX_VIFS];
	/*
	 * The BSSID store a station vif's bss_conf.bssid points at.  mac80211
	 * makes that field a POINTER into the interface's own managed-mode
	 * state (net/mac80211/iface.c:1931 `bss_conf.bssid =
	 * sdata->deflink.u.mgd.bssid`), so a driver may read it through the
	 * vif before the interface is ever told to connect.  This port kept
	 * the pointer NULL until the bridge assigned one, which happened to be
	 * harmless on the board images (VA 0 is device memory there, so the
	 * driver's ether_addr_equal() read zeros and returned "not this BSS")
	 * and is a data abort on Zephyr, where VA 0 is unmapped.  One store per
	 * vif, zero-initialised, is what the interface carries.
	 */
	u8			vif_bssid[CONFIG_LKPI80211_MAX_VIFS][ETH_ALEN];
	struct ieee80211_sta	*stas[CONFIG_LKPI80211_MAX_STAS];
	/*
	 * The per-vif wireless_dev the interface embeds in each of its own
	 * interfaces (net/mac80211/iface.c: `sdata->wdev`), which
	 * ieee80211_vif_to_wdev() hands back.  A compiled caller reads only its
	 * iftype (the firmware debug-trigger match) and its wiphy; netdev stays
	 * NULL because this port has no net_device per interface.
	 */
	struct wireless_dev	wdevs[CONFIG_LKPI80211_MAX_VIFS];
	u32			queue_stopped;	/* bit per AC, the queue family */
	u32			filter_total;	/* the last programmed filter */
	unsigned int		registered:1;
	unsigned int		scanning:1;
	/*
	 * The hardware-scan route's own state. `hw_scanning` is set while a
	 * firmware sweep is in flight (there the driver owns the dwell, so the
	 * end arrives as a call rather than as the bridge's walk running out),
	 * and `hw_scan_req` is the request object handed to ops->hw_scan: it
	 * must outlive that call, so it is held here until the completion or a
	 * cancel releases it.
	 */
	unsigned int		hw_scanning:1;
	/*
	 * The deferred receive queue (mac80211's local->rx_skb_queue, drained
	 * by its tasklet): ieee80211_rx_irqsafe only enqueues, and a worker
	 * delivers to the bridge.  Running the delivery inline in the caller
	 * deadlocks: the AC 7260's receive runs on the threaded IRQ, which also
	 * completes host commands, while the stack-side input takes the port
	 * serializer - so a frame handed up while another context holds the
	 * serializer inside a driver call that waits for a host command makes
	 * that command wait behind its own completion (measured on the board:
	 * SCD_QUEUE_CFG timed out and the driver force-fired an NMI).  Linux's
	 * irqsafe form exists exactly to break that chain.
	 */
	/*
	 * One queue, two threads: the driver's receive context enqueues and the
	 * executor below dequeues, so every access to the ring goes through the
	 * queue's own critical section.  It was a bare array of slots with
	 * head/tail/len counters until 2026-11-04, and the two contexts'
	 * reads and writes interleaved on the board: one skb freed by the
	 * producer while the consumer delivered it, a slot consumed twice, and
	 * a counter update lost per collision.  The board reported it as
	 * "free of a pointer outside the pool" / "double enqueue refused" /
	 * "unlink of an skb this queue does not own" right before the heap
	 * assertion, on every cell that made the queue overflow.
	 */
	struct sk_buff_head	rxq;
	/* the receive path's own boundary counters (driver handed up / linearize
	 * refused / delivered to the bridge), the discriminator a stalled
	 * receive count needs above the USB layer */
	unsigned int		rx_in;
	unsigned int		rx_lin_refused;
	struct work_struct	rx_work;
	struct workqueue_struct *rx_wq;
	unsigned long		rxq_drops;
	/* a frame the driver handed up while it was still owned by a queue: the
	 * same skb submitted twice, which the ring no longer turns into a
	 * corrupted slot but must still be counted and named */
	unsigned long		rxq_owned;
	/*
	 * The scan completion's own work (mac80211's local->scan_work): the
	 * driver's completion notification is delivered by the interface as an
	 * async handler that runs with the driver's mutex held
	 * (mvm/ops.c:iwl_mvm_async_handlers_by_context locks mvm->mutex around
	 * each ASYNC_LOCKED handler), while the MLME that consumes the
	 * completion walks back into the driver - the AC 7260's scan end
	 * changes the receive filter, which is iwl_mvm_configure_filter taking
	 * the same mvm->mutex again.  On Linux that cannot happen because
	 * ieee80211_scan_completed() only queues the scan work; forwarding to
	 * the bridge inline here makes the re-entry a self-deadlock on this
	 * port's non-recursive mutex (measured on the board 2026-10-26: the
	 * join stopped at add_chanctx, the async worker owned mvm->mutex and
	 * waited on it from configure_filter).  So the forward is a work on the
	 * system queue, which is one thread: it runs after the handler that
	 * queued it has returned and dropped the mutex.
	 */
	struct work_struct	scan_complete_work;
	struct ieee80211_scan_request *hw_scan_req;
	unsigned int		have_chanctx:1;
	/*
	 * The face's "the interface is running" bitmap, one bit per vif slot -
	 * mac80211's IEEE80211_SDATA_IN_DRIVER / SDATA_STATE_RUNNING pair in the
	 * one place this port needs it.  The interface marks a vif running only
	 * AFTER the driver's add_interface has returned (iface.c:1261 calls
	 * drv_add_interface, :1275 sets SDATA_STATE_RUNNING), and its active-
	 * interface iteration skips the ones that are not (util.c
	 * __iterate_interfaces).  A driver leans on that: the AC 7260's
	 * MAC-context setup walks the active interfaces to hand out MAC/TSF ids
	 * and treats "the vif is already there" as a resume, skipping the whole
	 * setup (mvm/mac-ctxt.c:258-268) - which is how a vif visible too early
	 * ends up with no MAC context in the firmware, no link initialisation,
	 * and a firmware assert on the first queue it configures.
	 */
	u32			vif_running;
	unsigned int		tx_ba_sessions;
	unsigned int		rx_frames;
	unsigned int		tx_completions;
	unsigned int		scan_completions;
	/*
	 * The queue wake's deferred half.  The driver's ieee80211_wake_queues
	 * arrives from its transmit completion (the USB drain thread), which
	 * holds the driver's own lock and must not take the port serializer;
	 * this work carries the wake to a context that can, and `tx_wake_cb`
	 * (registered by the adapter at attach) is the bridge's drain cue.
	 * `tx_wakes` counts the deliveries, so a gate that never reopens is
	 * visible in the counters rather than inferred.
	 */
	struct work_struct	tx_wake_work;
	/*
	 * The refusal's deferred half, kept separate from the wake above: a
	 * seam gate that refuses parks the frame in the txq engine, and what
	 * that needs is a driver drain - not another attempt at the bridge's
	 * pending frame.  Retrying the pending frame from the same work spins:
	 * the gate is still shut (the USB backlog is full), so the refusal
	 * re-arms the work at hundreds of thousands of hertz (2026-11-06
	 * P0b: 10.7M wakes in 35 s, uplink down to 2.8k frames/s).
	 */
	struct work_struct	tx_kick_work;
	void			(*tx_wake_cb)(void *arg);
	void			*tx_wake_arg;
	u32			tx_wakes;
	/*
	 * The beacon template (version 4).  The MLME owns beacon generation on
	 * every platform this port runs on: net80211 builds and transmits the
	 * beacon in the FreeBSD role, and the reserved-page path only needs the
	 * same bytes to hand the firmware.  Storing the frame the platform
	 * built keeps one source of truth instead of a second IE builder here.
	 */
	u8			*beacon_tpl;
	size_t			beacon_tpl_len;
	u16			beacon_tim_off;
	unsigned int		beacon_sets;
};

#define LKPI80211_CTX(_hw)	((struct lkpi80211_hw_ctx *)(_hw))

static const struct lkpi80211_bridge_ops *bridge_ops;
static void *bridge_arg;

/*
 * The aggregation registration.  ieee80211_start_tx_ba_session() is handed a
 * station and no hw, so the two callbacks are file-scope the same way
 * bridge_ops is: this port runs one hw, and the bridge installs its own pair
 * at attach and clears them at detach.  Without a registration the entry keeps
 * answering -EOPNOTSUPP, which is the honest answer for a port that has no
 * block-ack state machine behind it.
 */
static int (*ba_start_cb)(struct ieee80211_sta *sta, u16 tid, u16 timeout);
static void (*ba_stop_cb)(const u8 *ra, u16 tid);

/*
 * How often the driver reached the substitute's two completion entries.  A
 * sweep that never closes or a frame that never completes has two very
 * different shapes here: the driver never called (a deferred handler with no
 * executor, a TXQ that was never configured) or it called and the bridge did
 * not see it (the seam forward).  The bridge's own counters answer the
 * downstream half; these answer the driver's half, which no counter on the
 * bridge can.
 *
 * They are file-scope for the same reason lkpi80211_rx_counters' are
 * (linuxkpi_80211_helpers.c): this port runs one hw, and the board case that
 * reads them holds no hw pointer.
 */
static u32 lkpi80211_scan_completions;
static u32 lkpi80211_tx_completions;
/*
 * Frames handed to the driver's tx op.  Together with tx_completions this
 * is the port's one transport-independent in-flight count: the RTOS USB
 * engine's own backlog counter has no meaning on the kernelmod line
 * (that engine is not in the module), so the seam gate cannot be built on
 * it there.
 */
static u32 lkpi80211_tx_handed;
/*
 * Completions whose frame was not acknowledged (IEEE80211_TX_STAT_ACK clear).
 * The bridge counter `tx_completes` cannot separate "the driver reported the
 * frame done" from "the air acknowledged it": mvm reports both, and a join that
 * stays in AUTH while the AP never logs the authentication needs that split:
 * one completion but no AP-side authentication line.
 */
static u32 lkpi80211_tx_unacked;

/*
 * The vif-to-hw backlink. The Linux struct ieee80211_vif carries no hw
 * pointer; the substitute owns the mapping, so a vif handed to a lookup helper
 * (ieee80211_find_sta(vif, addr), the driver's own call at core.c:4821) still
 * resolves to the right station table. The table is this file's, sized by the
 * vif slots of every hw it allocated - one hw per registration in this port.
 */
static struct {
	struct ieee80211_vif *vif;
	struct ieee80211_hw *hw;
} vif_hw_map[CONFIG_LKPI80211_MAX_VIFS * 2];

static void
vif_hw_bind(struct ieee80211_vif *vif, struct ieee80211_hw *hw)
{
	unsigned int i;

	for (i = 0; i < sizeof(vif_hw_map) / sizeof(vif_hw_map[0]); i++) {
		if (vif_hw_map[i].vif == NULL || vif_hw_map[i].vif == vif) {
			vif_hw_map[i].vif = vif;
			vif_hw_map[i].hw = hw;
			return;
		}
	}
}

static void
vif_hw_unbind(struct ieee80211_vif *vif)
{
	unsigned int i;

	for (i = 0; i < sizeof(vif_hw_map) / sizeof(vif_hw_map[0]); i++)
		if (vif_hw_map[i].vif == vif) {
			vif_hw_map[i].vif = NULL;
			vif_hw_map[i].hw = NULL;
		}
}

static struct ieee80211_hw *
vif_hw(struct ieee80211_vif *vif)
{
	unsigned int i;

	for (i = 0; i < sizeof(vif_hw_map) / sizeof(vif_hw_map[0]); i++)
		if (vif_hw_map[i].vif == vif)
			return vif_hw_map[i].hw;
	return NULL;
}

void
lkpi80211_bridge_register(const struct lkpi80211_bridge_ops *ops, void *arg)
{

	bridge_ops = ops;
	bridge_arg = arg;
}

/* ------------------------------------------------------------------ */
/* the key table                                                       */
/* ------------------------------------------------------------------ */

/*
 * The keys the interface would keep in its own per-interface key_list.  In this
 * port the key policy lives with net80211 behind the bridge, and the driver is
 * told about each key through its set_key op; this table records those keys so
 * the interface's own key walk (ieee80211_iter_keys / ieee80211_iter_keys_rcu),
 * its per-key receive-sequence read (ieee80211_get_key_rx_seq) and its per-key
 * notices (ieee80211_key_mic_failure / ieee80211_key_replay) answer from what was
 * actually installed, rather than from a list that does not exist.
 *
 * Ownership: the interface owns the key object it hands the driver, and a driver
 * may keep the pointer (the AC 7260 stores it for the beacon-protection keys -
 * mvm/mac80211.c:4269 rcu_assign_pointer(mvmvif->bcn_prot.keys[..], key)).  The
 * bridge's own set_key caller allocates its key_conf and frees it as soon as the
 * call returns (components/net80211/ports/bridge/wlan_seam_adapter.c kzalloc/free around
 * lkpi80211_drv_key), so the substitute takes a stable copy, records it, and
 * hands THAT to the driver - the same ownership the interface's key_list gives.
 * A key is identified the way the interface identifies it: by (vif, sta, keyidx,
 * pairwise), which is what a DISABLE_KEY names.
 */
#ifndef CONFIG_LKPI80211_MAX_KEYS
#define CONFIG_LKPI80211_MAX_KEYS	8
#endif

struct lkpi80211_key_entry {
	unsigned int		used:1;
	struct ieee80211_hw	*hw;
	struct ieee80211_vif	*vif;
	struct ieee80211_sta	*sta;
	struct ieee80211_key_conf *conf;	/* heap copy, sizeof(*conf)+keylen */
	unsigned int		icverrors;
	unsigned int		replays;
	/*
	 * The per-TID receive sequence the interface keeps per key.  This port's
	 * receive IV checking is net80211's, on the bridge's side, so nothing
	 * advances it here: a read answers the key's initial value, which is the
	 * honest answer for a device that does not do RX IV checking itself.
	 */
	union {
		struct {
			u32 iv32;
			u16 iv16;
		} tkip[IEEE80211_NUM_TIDS];
		u8 pn[IEEE80211_NUM_TIDS + 1][IEEE80211_CCMP_PN_LEN];
	} rx;
};

static struct lkpi80211_key_entry lkpi80211_keys[CONFIG_LKPI80211_MAX_KEYS];

/* the record that owns this exact key object (what the driver was handed) */
static struct lkpi80211_key_entry *
lkpi80211_key_find_conf(struct ieee80211_key_conf *keyconf)
{
	unsigned int i;

	for (i = 0; i < CONFIG_LKPI80211_MAX_KEYS; i++)
		if (lkpi80211_keys[i].used && lkpi80211_keys[i].conf == keyconf)
			return &lkpi80211_keys[i];
	return NULL;
}

/* the record for this key identity, the way a DISABLE_KEY names it */
static struct lkpi80211_key_entry *
lkpi80211_key_find_id(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
    struct ieee80211_sta *sta, s8 keyidx, bool pairwise)
{
	unsigned int i;

	for (i = 0; i < CONFIG_LKPI80211_MAX_KEYS; i++) {
		struct lkpi80211_key_entry *e = &lkpi80211_keys[i];
		bool e_pairwise;

		if (!e->used || e->conf == NULL || e->hw != hw)
			continue;
		if (e->vif != vif || e->sta != sta || e->conf->keyidx != keyidx)
			continue;
		e_pairwise = (e->conf->flags & IEEE80211_KEY_FLAG_PAIRWISE) != 0;
		if (e_pairwise == pairwise)
			return e;
	}
	return NULL;
}

static void
lkpi80211_key_release(struct lkpi80211_key_entry *e)
{

	kfree(e->conf);
	memset(e, 0, sizeof(*e));
}

/*
 * Take a stable copy of `key`, record it, and return the record (whose ->conf
 * is the object the driver is to be handed).  Returns NULL if the table is full
 * or the copy cannot be made; the caller must then fail the set_key - a driver
 * that wrote a CAM entry the transmit path cannot name is worse than a key the
 * stack reports as not installed.
 */
static struct lkpi80211_key_entry *
lkpi80211_key_install(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
    struct ieee80211_sta *sta, struct ieee80211_key_conf *key)
{
	struct lkpi80211_key_entry *e;
	struct ieee80211_key_conf *copy;
	bool pairwise = (key->flags & IEEE80211_KEY_FLAG_PAIRWISE) != 0;
	unsigned int i;

	/* a re-set of the same key replaces its record */
	e = lkpi80211_key_find_id(hw, vif, sta, key->keyidx, pairwise);
	if (e != NULL) {
		kfree(e->conf);
		e->conf = NULL;
	} else {
		for (i = 0; i < CONFIG_LKPI80211_MAX_KEYS; i++)
			if (!lkpi80211_keys[i].used)
				break;
		if (i == CONFIG_LKPI80211_MAX_KEYS) {
			lkpi_printf(ULOG_WARNING_LEVEL, "lkpi80211: key table full; key %d not tracked\n",
			    key->keyidx);
			return NULL;
		}
		e = &lkpi80211_keys[i];
		e->used = 1;
	}
	copy = kzalloc(sizeof(*copy) + key->keylen, GFP_KERNEL);
	if (copy == NULL) {
		e->used = 0;
		e->conf = NULL;
		return NULL;
	}
	memcpy(copy, key, sizeof(*copy) + key->keylen);
	e->hw = hw;
	e->vif = vif;
	e->sta = sta;
	e->conf = copy;
	memset(&e->rx, 0, sizeof(e->rx));
	e->icverrors = 0;
	e->replays = 0;
	return e;
}

/*
 * The stable object for a key identity, or NULL when the table has no record.
 * The transmit path caches this pointer and hands it to the driver as
 * info->control.hw_key; the caller must not free it (the table owns it).
 */
struct ieee80211_key_conf *
lkpi80211_key_conf_get(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
    struct ieee80211_sta *sta, int keyidx, int pairwise)
{
	struct lkpi80211_key_entry *e;

	if (hw == NULL || vif == NULL)
		return NULL;
	e = lkpi80211_key_find_id(hw, vif, sta, (s8)keyidx, pairwise != 0);
	return e != NULL ? e->conf : NULL;
}

static void
lkpi80211_key_drop(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
    struct ieee80211_sta *sta, struct ieee80211_key_conf *key)
{
	struct lkpi80211_key_entry *e;

	e = lkpi80211_key_find_conf(key);
	if (e == NULL)
		e = lkpi80211_key_find_id(hw, vif, sta, key->keyidx,
		    (key->flags & IEEE80211_KEY_FLAG_PAIRWISE) != 0);
	if (e != NULL)
		lkpi80211_key_release(e);
}

static void
lkpi80211_keys_drop_hw(struct ieee80211_hw *hw)
{
	unsigned int i;

	for (i = 0; i < CONFIG_LKPI80211_MAX_KEYS; i++)
		if (lkpi80211_keys[i].used && lkpi80211_keys[i].hw == hw)
			lkpi80211_key_release(&lkpi80211_keys[i]);
}

/* ------------------------------------------------------------------ */
/* the rate-control algorithm registry                                 */
/* ------------------------------------------------------------------ */

/*
 * The algorithms a driver registers at module init.  The interface keeps them
 * in a list and looks one up by name when it needs to pick rates; this port's
 * transmit path is driven by the bridge (which does not consult mac80211 rate
 * control), so the registry is what a registration has to mean here: the ops
 * are remembered and a duplicate name is refused, exactly as the interface
 * refuses it, so the driver's own module-init ordering still holds.
 */
#ifndef CONFIG_LKPI80211_MAX_RC
#define CONFIG_LKPI80211_MAX_RC	4
#endif

static const struct rate_control_ops *lkpi80211_rc_ops[CONFIG_LKPI80211_MAX_RC];

/* ------------------------------------------------------------------ */
/* hw allocation (driver calls: core.c:7813 ieee80211_alloc_hw)         */
/* ------------------------------------------------------------------ */

struct ieee80211_hw *
ieee80211_alloc_hw(size_t priv_data_len, const struct ieee80211_ops *ops)
{
	struct lkpi80211_hw_ctx *ctx;
	unsigned int i;

	if (ops == NULL) {
		lkpi_printf(ULOG_ERROR_LEVEL, "lkpi80211: alloc_hw without an ops table\n");
		return NULL;
	}
	/*
	 * One block: the context, then the driver's private area. The vif/sta
	 * areas themselves are allocated later, when the driver's own sizes are
	 * known (it sets hw->vif_data_size in probe, before registering).
	 */
	ctx = kzalloc(sizeof(*ctx) + priv_data_len, GFP_KERNEL);
	if (ctx == NULL) {
		lkpi_printf(ULOG_ERROR_LEVEL, "lkpi80211: no memory for an hw context\n");
		return NULL;
	}
	ctx->ops = ops;
	ctx->hw.priv = (u8 *)ctx + sizeof(*ctx);
	ctx->hw.wiphy = &ctx->wiphy;
	/*
	 * The wiphy defaults the kernel gives a registering driver
	 * (net/wireless/core.c:689-692, wiphy_new_nm): a threshold of 0 is not
	 * one of them.  rtw88's transmit descriptor asks
	 * `skb->len > hw->wiphy->rts_threshold` (tx.c:369) and turns RTS on for
	 * every frame when the field is zero, because kzalloc zeroed it - a
	 * full RTS/CTS exchange in front of every PPDU, paid at the legacy rate
	 * on a 126-byte frame.  The linuxnative GT runs the same driver against
	 * these defaults; this is parity, not a tuning lever.
	 */
	ctx->wiphy.rts_threshold = (u32)-1;
	ctx->wiphy.frag_threshold = (u32)-1;
	/*
	 * The receive queue's lock before anything can enqueue into it.  kzalloc
	 * leaves the lock all zero, which only works while the spinlock is an
	 * IRQ-mask word; init it explicitly so the queue owns its lock the way
	 * the contract header says (spin_lock_init + ring reset).
	 */
	lkpi_skb_queue_init(&ctx->rxq);
	/*
	 * The deferred-receive executor: the interface's own receive thread.
	 * One queue, one worker - the receive order is the order the driver
	 * handed the frames up, which the parser relies on (scan results and
	 * the association exchange both read their sequence from it).
	 */
	INIT_WORK(&ctx->rx_work, lkpi80211_rx_work);
	ctx->rx_wq = lkpi_alloc_workqueue("lkpi80211-rx", 0, 1);
	if (ctx->rx_wq == NULL) {
		lkpi_printf(ULOG_ERROR_LEVEL, "lkpi80211: no receive executor\n");
		kfree(ctx);
		return NULL;
	}
	/* the scan completion's forward to the bridge, deferred for the reason
	 * its field states in the context above */
	INIT_WORK(&ctx->scan_complete_work, lkpi80211_scan_complete_work);
	/* the queue wake's deferred forward: the driver raises it from its
	 * transmit completion, which must not enter the bridge */
	INIT_WORK(&ctx->tx_wake_work, lkpi80211_tx_wake_work);
	INIT_WORK(&ctx->tx_kick_work, lkpi80211_tx_kick_work);
	/* the queue count the driver reads back (core.c:7891 sets 4; the
	 * engine's own default matches so a driver that does not set it still
	 * gets a workable value) */
	ctx->hw.queues = 4;
	for (i = 0; i < IEEE80211_NUM_ACS; i++)
		ctx->hw.conf.chandef.chan = &ctx->chan;
	lkpi_printf(ULOG_INFO_LEVEL, "lkpi80211: hw allocated priv=%u ctx=%u\n",
	    (unsigned)priv_data_len, (unsigned)sizeof(*ctx));
	return &ctx->hw;
}

void
ieee80211_free_hw(struct ieee80211_hw *hw)
{
	struct lkpi80211_hw_ctx *ctx;
	unsigned int i;

	if (hw == NULL)
		return;
	ctx = LKPI80211_CTX(hw);
	if (ctx->registered) {
		lkpi_printf(ULOG_WARNING_LEVEL, "lkpi80211: free_hw while registered; unregistering\n");
		ieee80211_unregister_hw(hw);
	}
	/* stations before interfaces: a station's queues belong to its vif too */
	for (i = 0; i < CONFIG_LKPI80211_MAX_STAS; i++) {
		if (ctx->stas[i] != NULL)
			lkpi_txq_free_sta(ctx->stas[i]);
		kfree(ctx->stas[i]);
	}
	for (i = 0; i < CONFIG_LKPI80211_MAX_VIFS; i++) {
		if (ctx->vifs[i] != NULL)
			lkpi_txq_free_vif(ctx->vifs[i]);
		kfree(ctx->vifs[i]);
	}
	/* the receive executor before the context it sits in: no delivery can be
	 * in flight after the drain returns */
	if (ctx->rx_wq != NULL) {
		lkpi_work_flush(&ctx->rx_work);
		lkpi_destroy_workqueue(ctx->rx_wq);
		ctx->rx_wq = NULL;
	}
	/* the queue's own drain: the executor is gone, so each skb that is still
	 * linked is ours alone to release (the purge dequeues under the queue
	 * lock, so a late producer cannot splice a new one in behind the walk) */
	lkpi_skb_queue_purge(&ctx->rxq);
	kfree(ctx);
}

/* ------------------------------------------------------------------ */
/* registration (driver: core.c:7941 register / :7984 unregister)       */
/* ------------------------------------------------------------------ */

int
ieee80211_register_hw(struct ieee80211_hw *hw)
{
	struct lkpi80211_hw_ctx *ctx;
	int ret;

	if (hw == NULL)
		return -EINVAL;
	ctx = LKPI80211_CTX(hw);
	if (ctx->registered)
		return -EALREADY;
	/*
	 * The interface address the driver registered, into the permanent one:
	 * the driver fills wiphy->addresses[0] while it probes (the AC 7260 from
	 * its own NVM, mvm/mac80211.c:568-570) and the interface's own
	 * registration copies the first entry into perm_addr (net/wireless/
	 * core.c:976-977, wiphy_register).  The bridge reads perm_addr when it
	 * attaches, so without the copy the interface comes up with an all-zero
	 * address - and that address is what the driver hands the firmware in
	 * the MAC context it programs for the vif.
	 */
	if (ctx->wiphy.addresses != NULL && ctx->wiphy.n_addresses > 0 &&
	    is_valid_ether_addr(ctx->wiphy.addresses[0].addr)) {
		memcpy(ctx->wiphy.perm_addr, ctx->wiphy.addresses[0].addr,
		    ETH_ALEN);
	} else {
		lkpi_printf(ULOG_WARNING_LEVEL,
		    "lkpi80211: the driver registered no usable address (n_addresses=%u); the interface keeps the zero address\n",
		    (unsigned)ctx->wiphy.n_addresses);
	}
	if (bridge_ops == NULL || bridge_ops->attach == NULL) {
		/*
		 * No bridge means no net80211 behind the face: the radio could
		 * be powered but nothing would see a frame. Fail honestly - a
		 * silent success would leave the driver believing it is live.
		 */
		lkpi_printf(ULOG_INFO_LEVEL, "lkpi80211: register_hw without a bridge (-ENODEV)\n");
		return -ENODEV;
	}
	ret = bridge_ops->attach(hw);
	if (ret != 0) {
		lkpi_printf(ULOG_ERROR_LEVEL, "lkpi80211: bridge attach failed (%d)\n", ret);
		return ret;
	}
	/*
	 * The wiphy's device backlink is the USB lane's device (the driver was
	 * probed with it and reads it back through hw->wiphy->dev at its debugfs
	 * site); the substitute binds whatever the attach hook installed, so a
	 * bridge that has no device leaves it NULL and the driver's own
	 * null-guarded debugfs path stays quiet.
	 */
	set_wiphy_dev(&ctx->wiphy, ctx->bus_dev);
	ctx->registered = 1;
	lkpi_printf(ULOG_INFO_LEVEL, "lkpi80211: hw registered\n");
	return 0;
}

void
ieee80211_unregister_hw(struct ieee80211_hw *hw)
{
	struct lkpi80211_hw_ctx *ctx;
	unsigned int i;

	if (hw == NULL)
		return;
	ctx = LKPI80211_CTX(hw);
	if (!ctx->registered)
		return;
	if (bridge_ops != NULL && bridge_ops->detach != NULL)
		bridge_ops->detach(hw);
	for (i = 0; i < CONFIG_LKPI80211_MAX_VIFS; i++) {
		if (ctx->vifs[i] != NULL) {
			vif_hw_unbind(ctx->vifs[i]);
			kfree(ctx->vifs[i]);
			ctx->vifs[i] = NULL;
		}
	}
	for (i = 0; i < CONFIG_LKPI80211_MAX_STAS; i++) {
		if (ctx->stas[i] != NULL) {
			kfree(ctx->stas[i]);
			ctx->stas[i] = NULL;
		}
	}
	ctx->registered = 0;
	ctx->scanning = 0;
	ctx->queue_stopped = 0;
	lkpi80211_keys_drop_hw(hw);
	lkpi_printf(ULOG_INFO_LEVEL, "lkpi80211: hw unregistered\n");
}

/* ------------------------------------------------------------------ */
/* rx / tx status (driver: core.c:6423, :6531 rx; :5171 tx status)      */
/* ------------------------------------------------------------------ */

/*
 * The receive boundary's frame rebuild. The vendored receive path keeps a frame
 * larger than its (128-byte) linear request in page fragments
 * (third-party/iwlwifi/mvm/rx.c:80-91), and this port's net80211 side speaks
 * linear frames - the bridge copies a frame's bytes out of one buffer. So the
 * single entry every receive path funnels through materializes the whole frame
 * before anything else reads it: the substitute's own linearization, in the
 * place the interface's own receive processing would have run (net/mac80211/rx.c
 * hands the stack a frame it has already pulled together). The original
 * buffer's release puts the fragment pages back, so only the new buffer lives
 * on. A refused allocation drops the frame loudly once - a silent drop here is
 * the "empty scan table while the radio hears beacons" failure this port has
 * paid for before.
 */
static struct sk_buff *
lkpi80211_rx_linearize(struct ieee80211_hw *hw, struct sk_buff *skb)
{
	struct sk_buff *lin;
	unsigned char *p;
	unsigned int total;

	if (skb->data_len == 0)
		return skb;		/* already linear: the frame is the buffer */
	(void)hw;
	total = skb->len;
	lin = lkpi_dev_alloc_skb(total, GFP_ATOMIC);
	if (lin == NULL) {
		static bool said;

		if (!said) {
			said = true;
			lkpi_printf(ULOG_ERROR_LEVEL,
			    "lkpi80211: rx frame of %u bytes could not be linearized; frame dropped\n",
			    total);
		}
		lkpi_skb_free(skb);
		return NULL;
	}
	p = lkpi_skb_put(lin, total);
	if (p == NULL || skb_copy_bits(skb, 0, p, (int)total) != 0) {
		lkpi_printf(ULOG_ERROR_LEVEL, "lkpi80211: rx frame rebuild failed; frame dropped\n");
		lkpi_skb_free(lin);
		lkpi_skb_free(skb);
		return NULL;
	}
	memcpy(lin->cb, skb->cb, sizeof(lin->cb));
	lin->protocol = skb->protocol;
	lkpi_skb_free(skb);
	return lin;
}

/*
 * The deferred receive worker: what ieee80211_rx_irqsafe enqueued, delivered to
 * the bridge from its own context.  Linux drains the same queue from a tasklet
 * (net/mac80211/rx.c: ieee80211_rx_irqsafe), and the reason is the one this
 * port measured: the frame's delivery enters the stack under the port
 * serializer, while the driver's receive context (here the PCI threaded IRQ)
 * is also the context that completes host commands - a delivery running inline
 * there can deadlock a command whose completion it is itself carrying.
 */
/* The context whose boundary counters the always-built accessor reports (the
 * census pointer below exists only in census images). */
static struct lkpi80211_hw_ctx *lkpi_rx_ctx;

#ifdef CONFIG_LKPI_CENSUS
/*
 * What one frame costs between this port's queue and the stack's handoff: the
 * call below runs the bridge, net80211's input and the presentation layer's
 * delivery, so this histogram is the shared stack's share of a frame - the
 * other end of the question the USB face's `cb` histogram opens (that one is
 * the driver's own parse and enqueue).
 */
static struct lkpi_census_histo lkpi_80211_stack;

/* The context whose receive queue the snapshot reports.  The census face is
 * called without a handle (the image's print takes no arguments), so it keeps
 * the last context this module was given; a port runs one wireless hardware
 * instance per boot, and the alternative - passing a handle down the whole
 * census chain - would change the other modules' faces too. */
static struct lkpi80211_hw_ctx *lkpi_80211_ctx;

void
lkpi_80211_census_reset(void)
{

	lkpi_census_histo_reset(&lkpi_80211_stack);
	/* the drops counter belongs to the phase too: a drop before this phase's
	 * reset must not be charged to it (and the driver's own counters above
	 * already carry the connection's lifetime total) */
	if (lkpi_80211_ctx != NULL)
		lkpi_80211_ctx->rxq_drops = 0;
}

void
lkpi_80211_census_print(void)
{

	lkpi_census_histo_print("perf census: A 80211 stack", &lkpi_80211_stack);
	/* The receive queue's overflow count.  This is the one loss in the
	 * receive chain that leaves no other trace: the queue's contract drops the
	 * OLDEST frame when it is full (see ieee80211_rx_irqsafe below), so a
	 * frame the driver delivered - an ACK among them - can vanish with the
	 * driver reporting success.  It was counted and never reported, which is
	 * the same as not having the counter at all. */
	lkpi_printf(ULOG_INFO_LEVEL,
	    "perf census: A 80211 rxq drops=%lu owned=%lu depth=%u\n",
	    lkpi_80211_ctx != NULL ? lkpi_80211_ctx->rxq_drops : 0u,
	    lkpi_80211_ctx != NULL ? lkpi_80211_ctx->rxq_owned : 0u,
	    (unsigned)CONFIG_LKPI80211_RXQ_DEPTH);
}
#endif /* CONFIG_LKPI_CENSUS */

static void
lkpi80211_rx_work(struct work_struct *w)
{
	struct lkpi80211_hw_ctx *ctx =
	    container_of(w, struct lkpi80211_hw_ctx, rx_work);

	for (;;) {
		struct sk_buff *skb;
		struct ieee80211_rx_status *rs;

		/* one dequeue per pass: the queue is the only thing the producer
		 * shares with this thread, and the pop is its critical section */
		skb = lkpi_skb_dequeue(&ctx->rxq);
		if (skb == NULL)
			return;

		rs = (struct ieee80211_rx_status *)skb->cb;
		ctx->rx_frames++;
#if LKPI_TCP_TRACE_ENABLED
		/*
		 * The acknowledgement path's second and third boundaries: the
		 * driver stamped the irqsafe entry into the buffer's hardware
		 * timestamp slot, and this worker is where the frame leaves the
		 * queue for the bridge. The record stays open across the bridge
		 * call, because the netif input runs inside it and fills in the
		 * rest.
		 */
		lkpi_tcp_trace_frame_begin(
		    (uint64_t)skb_hwtstamps(skb)->hwtstamp,
		    lkpi_census_now_ns());
#endif
		if (bridge_ops != NULL && bridge_ops->rx != NULL) {
#ifdef CONFIG_LKPI_CENSUS
			u64 t0 = lkpi_census_now_ns();

			bridge_ops->rx(&ctx->hw, rs, skb);
			lkpi_census_histo_add(&lkpi_80211_stack,
			    lkpi_census_now_ns() - t0);
#else
			bridge_ops->rx(&ctx->hw, rs, skb);
#endif
		} else {
			lkpi_printf(ULOG_ERROR_LEVEL,
			    "lkpi80211: rx with no bridge; frame dropped\n");
		}
#if LKPI_TCP_TRACE_ENABLED
		lkpi_tcp_trace_frame_end();
#endif
		memset(skb->cb, 0, sizeof(skb->cb));
		lkpi_skb_free(skb);
	}
}

void
ieee80211_rx_irqsafe(struct ieee80211_hw *hw, struct sk_buff *skb)
{
	struct lkpi80211_hw_ctx *ctx;

	if (hw == NULL || skb == NULL)
		return;
	ctx = LKPI80211_CTX(hw);
	lkpi_rx_ctx = ctx;
	ctx->rx_in++;
	skb = lkpi80211_rx_linearize(hw, skb);
	if (skb == NULL) {
		ctx->rx_lin_refused++;
		return;		/* refused, freed, and it said so */
	}
#if LKPI_TCP_TRACE_ENABLED
	{
		uint64_t t_now = lkpi_census_now_ns();

		/*
		 * The driver's share of the path is settled here, on the thread
		 * that ran it: the receive worker runs later, and by then the next
		 * completion's stamp may have replaced this one. Data frames only -
		 * in the uplink phase the peer's acknowledgements are the only data
		 * frames the board receives.
		 */
		if (skb->len >= 24u && (skb->data[0] & 0x0cu) == 0x08u)
			lkpi_tcp_trace_usb_to_rxq(t_now);
		/*
		 * The receive boundary's own stamp, carried on the buffer itself:
		 * the queue between here and the worker is the one hop that would
		 * otherwise lose a per-frame record, and this field exists for
		 * exactly this kind of timestamp.
		 */
		skb_hwtstamps(skb)->hwtstamp = (ktime_t)t_now;
	}
#endif
	/*
	 * A driver that leaves the FCS on the frames it hands up says so once, at
	 * probe (IEEE80211_HW_RX_INCLUDES_FCS), and those four octets come off
	 * here - at the entry every receive path funnels through.  The 8821CU's
	 * USB receive path calls this directly rather than going through
	 * ieee80211_rx_napi, so a trim placed only in the napi entry never ran for
	 * it: every frame reached the stack four octets longer than its own
	 * element stream, the imported parser ended it with is_rx_elem_toosmall
	 * (input.c:2122) before it could reach the scan table, and the sweep came
	 * back empty while the radio was hearing beacons.
	 */
	if (ieee80211_hw_check(hw, RX_INCLUDES_FCS) && skb->len > ETH_FCS_LEN)
		skb_trim(skb, skb->len - ETH_FCS_LEN);
	ctx = LKPI80211_CTX(hw);
#ifdef CONFIG_LKPI_CENSUS
	lkpi_80211_ctx = ctx;
#endif
	/*
	 * Irqsafe means enqueue-and-return: the caller is a driver receive
	 * context (an interrupt thread, a bus worker) and must not run the
	 * stack's input there.  Linux's own contract for this entry is exactly
	 * that ("irqsafe" = the real processing is deferred), and the port's
	 * consumer depends on it, because the bridge's input takes the port
	 * serializer - the same lock a driver call can hold while waiting for a
	 * host command that only this caller can complete.  A full queue drops
	 * the oldest frame and counts the loss; that frame is unlinked first, so
	 * the enqueueing thread releases it, and the worker releases the one it
	 * delivered.
	 */
	if (skb->list != NULL) {
		/*
		 * The driver handed up an skb a queue still owns: the same buffer
		 * submitted twice.  It used to be enqueued again, which is how the
		 * ring got a slot that two deliveries owned; now it is refused and
		 * named, and the reference that is already in flight stays with
		 * its owner (releasing it here would free a live buffer).
		 */
		ctx->rxq_owned++;
		if (ctx->rxq_owned == 1 || (ctx->rxq_owned % 64) == 0)
			lkpi_printf(ULOG_ERROR_LEVEL,
			    "lkpi80211: rx skb already owned by a queue (count=%lu); refused\n",
			    ctx->rxq_owned);
	} else {
		struct sk_buff *old = NULL;
		unsigned long long flags;

		/*
		 * The dequeue-and-append pair is one critical section: on a
		 * single core the tick can preempt this thread between the two,
		 * and the old array lost an update exactly there.  osCriticalEnter
		 * masks interrupts (the same mechanism the USB engine's rings
		 * use), and nested sections restore the caller's state.
		 */
		flags = lkpi_spin_lock_irqsave(&ctx->rxq.lock);
		if (skb_queue_len(&ctx->rxq) >= CONFIG_LKPI80211_RXQ_DEPTH) {
			old = __skb_dequeue(&ctx->rxq);
			ctx->rxq_drops++;
		}
		__skb_queue_tail(&ctx->rxq, skb);
		lkpi_spin_unlock_irqrestore(&ctx->rxq.lock, flags);
		/* the dropped frame is unlinked from the queue, so only this
		 * thread can still reach it; releasing it outside the critical
		 * section keeps the masked window to the list surgery */
		if (old != NULL)
			lkpi_skb_free(old);
	}
	if (ctx->rx_wq != NULL)
		(void)queue_work(ctx->rx_wq, &ctx->rx_work);
	else
		lkpi80211_rx_work(&ctx->rx_work);
}

void
lkpi80211_rx_flush(struct ieee80211_hw *hw)
{
	struct lkpi80211_hw_ctx *ctx;

	if (hw == NULL)
		return;
	ctx = LKPI80211_CTX(hw);
	if (ctx->rx_wq != NULL)
		lkpi_work_flush(&ctx->rx_work);
	else
		lkpi80211_rx_work(&ctx->rx_work);
}

/*
 * The one transmit-completion body.  ieee80211_tx_status_irqsafe() is the
 * interface's deferred form, ieee80211_tx_status_ext()/ieee80211_tx_status_skb()
 * its synchronous forms (net/mac80211/status.c); this port defers nothing, so
 * all three end here - one mechanism, one body, so a frame cannot be reported
 * twice through two entry points that drifted apart.
 */
static void
lkpi80211_tx_complete(struct ieee80211_hw *hw, struct sk_buff *skb)
{
	struct lkpi80211_hw_ctx *ctx;

	if (hw == NULL || skb == NULL)
		return;
	ctx = LKPI80211_CTX(hw);
	ctx->tx_completions++;
	lkpi80211_tx_completions++;
	/*
	 * The completion callback a driver may have registered on this frame
	 * (mac80211 calls it before releasing the skb; the driver's tx path
	 * relies on it for its urb return). It is read from the control block
	 * before the block is cleared.
	 */
	{
		struct ieee80211_tx_info *info = (struct ieee80211_tx_info *)skb->cb;
		void (*fn)(void *) = (void (*)(void *))info->status.status_driver_data[0];
		u16 fc = 0u;
		int ack = !!(info->flags & IEEE80211_TX_STAT_ACK);

		if (info->status.rates[0].idx >= 0) {
			/* the driver marked a completion callback in slot 0's
			 * data convention used by this project's shim */
		}
		(void)fn;
		if (skb->data != NULL && skb->len >= 2u)
			fc = (u16)(skb->data[0] | ((u16)skb->data[1] << 8));
		/*
		 * The air's half of the completion: mvm sets
		 * IEEE80211_TX_STAT_ACK from REPLY_TX's status
		 * (mvm/tx.c:1605), so a frame reported done without the flag
		 * was retried to the limit or refused.  Counting the failures
		 * beside the completions is what lets a join say "the frame was
		 * handed to the device but never acknowledged" instead of only
		 * "one completion arrived".
		 */
		if (!ack)
			lkpi80211_tx_unacked++;
#if defined(LKPI_JOIN_TRACE)
		{
			static unsigned int said;

			if (said < 16u) {
				said++;
				lkpi_printf(ULOG_ERROR_LEVEL,
				    "lkpi80211: tx done #%u fc=%04x ack=%d len=%u\n",
				    said, fc, ack, (unsigned)skb->len);
			}
		}
#else
		(void)fc;
#endif
	}
	if (bridge_ops != NULL && bridge_ops->tx_complete != NULL)
		bridge_ops->tx_complete(hw, skb);
	memset(skb->cb, 0, sizeof(skb->cb));
	/* the substitute owns the release (the caller has stopped caring) */
	lkpi_skb_free(skb);
	/*
	 * A completion is a slot opening on the air: every frame the driver
	 * left behind (its own tx_queue[ep], the port txq, the seam's backlog)
	 * is one frame the stack still wants sent.  Linux mac80211 reopens the
	 * txqs from the status path for the same reason (status.c ->
	 * ieee80211_tx_status -> __ieee80211_wake_txqs); without this the pump
	 * only restarts when a *new* frame arrives, so a burst that filled the
	 * driver's queue and then stopped cannot drain itself - the frames sit
	 * in the pool holding every header slot until the whole data path,
	 * receive included, starves (w6-04: tx q=130, heldnow=134, ping dead).
	 */
	lkpi80211_tx_wake_defer(hw);
}

void
ieee80211_tx_status_irqsafe(struct ieee80211_hw *hw, struct sk_buff *skb)
{

	lkpi80211_tx_complete(hw, skb);
}

void
ieee80211_tx_status_ext(struct ieee80211_hw *hw,
    struct ieee80211_tx_status *status)
{

	/*
	 * [LNX] net/mac80211/status.c:ieee80211_tx_status_ext.  The interface's
	 * body walks its own rate control and station bookkeeping; this port's
	 * equivalent is the completion body above, so the substance carried here
	 * is the frame it names (status->skb).  A caller that hands no skb has
	 * nothing for this port to complete and returns.
	 */
	if (status == NULL || status->skb == NULL)
		return;
	lkpi80211_tx_complete(hw, status->skb);
}

void
ieee80211_tx_status_skb(struct ieee80211_hw *hw, struct sk_buff *skb)
{

	/* [LNX] net/mac80211/status.c:ieee80211_tx_status_skb - the skb form of
	 * the same completion, which the AC 7260's own transmit-completion path
	 * calls (mvm/tx.c:1685,2066) */
	lkpi80211_tx_complete(hw, skb);
}

/* ------------------------------------------------------------------ */
/* station lookup (driver: core.c:4821 find_sta, :4886 by_ifaddr)       */
/* ------------------------------------------------------------------ */

struct ieee80211_sta *
ieee80211_find_sta(struct ieee80211_vif *vif, const u8 *addr)
{
	struct lkpi80211_hw_ctx *ctx;
	unsigned int i;

	struct ieee80211_hw *hw;

	if (vif == NULL || addr == NULL)
		return NULL;
	hw = vif_hw(vif);
	if (hw == NULL)
		return NULL;
	ctx = LKPI80211_CTX(hw);
	for (i = 0; i < CONFIG_LKPI80211_MAX_STAS; i++) {
		struct ieee80211_sta *sta = ctx->stas[i];

		if (sta != NULL && memcmp(sta->addr, addr, 6) == 0)
			return sta;
	}
	return NULL;
}

struct ieee80211_sta *
ieee80211_find_sta_by_ifaddr(struct ieee80211_hw *hw, const u8 *addr,
    const u8 *localaddr)
{
	struct lkpi80211_hw_ctx *ctx;
	unsigned int i;

	(void)localaddr;	/* one interface per hw in this port */
	if (hw == NULL || addr == NULL)
		return NULL;
	ctx = LKPI80211_CTX(hw);
	for (i = 0; i < CONFIG_LKPI80211_MAX_STAS; i++) {
		struct ieee80211_sta *sta = ctx->stas[i];

		if (sta != NULL && memcmp(sta->addr, addr, 6) == 0)
			return sta;
	}
	return NULL;
}

void
ieee80211_iterate_active_interfaces_atomic(struct ieee80211_hw *hw,
    u32 iter_flags,
    void (*iterator)(void *data, u8 *mac, struct ieee80211_vif *vif),
    void *data)
{
	struct lkpi80211_hw_ctx *ctx;
	unsigned int i;

	(void)iter_flags;
	if (hw == NULL || iterator == NULL)
		return;
	ctx = LKPI80211_CTX(hw);
	for (i = 0; i < CONFIG_LKPI80211_MAX_VIFS; i++) {
		struct ieee80211_vif *vif = ctx->vifs[i];

		/* the interface's own filter (util.c __iterate_interfaces): an
		 * interface that is not running yet is not in the driver's view -
		 * which is what keeps a driver's add_interface from finding the
		 * vif it is adding */
		if (vif == NULL || (ctx->vif_running & (1u << i)) == 0)
			continue;
		iterator(data, vif->addr, vif);
	}
}

void
ieee80211_iterate_stations_atomic(struct ieee80211_hw *hw,
    void (*iterator)(void *data, struct ieee80211_sta *sta), void *data)
{
	struct lkpi80211_hw_ctx *ctx;
	unsigned int i;

	if (hw == NULL || iterator == NULL)
		return;
	ctx = LKPI80211_CTX(hw);
	for (i = 0; i < CONFIG_LKPI80211_MAX_STAS; i++) {
		if (ctx->stas[i] != NULL)
			iterator(data, ctx->stas[i]);
	}
}

void
ieee80211_iterate_interfaces(struct ieee80211_hw *hw, u32 iter_flags,
    void (*iterator)(void *data, u8 *mac, struct ieee80211_vif *vif),
    void *data)
{

	/*
	 * [LNX] net/mac80211/util.c:ieee80211_iterate_interfaces.  The
	 * interface's body takes its iflist_mtx and walks local->interfaces,
	 * skipping monitors and AP-VLANs and (for the ACTIVE flag) interfaces
	 * not in the driver; this port's interfaces are the vif table and every
	 * one is in the driver once added, so the walk is the atomic form's -
	 * the same interfaces, in slot order - and the non-atomic form adds only
	 * the sleeping allowance the port does not need to distinguish.
	 * ieee80211_iterate_active_interfaces() (an inline in the face) passes
	 * the ACTIVE flag through to here.
	 */
	ieee80211_iterate_active_interfaces_atomic(hw, iter_flags, iterator, data);
}

/* ------------------------------------------------------------------ */
/* the key-table walk and the per-key notices                          */
/* ------------------------------------------------------------------ */

void
ieee80211_iter_keys(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
    void (*iter)(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
		 struct ieee80211_sta *sta, struct ieee80211_key_conf *key,
		 void *data),
    void *iter_data)
{
	unsigned int i;

	/*
	 * [LNX] net/mac80211/key.c:ieee80211_iter_keys walks the stack's own
	 * key_list.  This port has no stack-side key_list; the keys it was told
	 * about are recorded in lkpi80211_keys (see lkpi80211_key_record), and
	 * the walk hands back exactly those, filtered to the requested vif when
	 * one is named - the same (hw, vif, sta, key) tuple the interface's
	 * callback receives.
	 */
	if (hw == NULL || iter == NULL)
		return;
	for (i = 0; i < CONFIG_LKPI80211_MAX_KEYS; i++) {
		struct lkpi80211_key_entry *e = &lkpi80211_keys[i];

		if (!e->used || e->conf == NULL || e->hw != hw)
			continue;
		if (vif != NULL && e->vif != vif)
			continue;
		iter(hw, e->vif, e->sta, e->conf, iter_data);
	}
}

void
ieee80211_iter_keys_rcu(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
    void (*iter)(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
		 struct ieee80211_sta *sta, struct ieee80211_key_conf *key,
		 void *data),
    void *iter_data)
{

	/* [LNX] net/mac80211/key.c:ieee80211_iter_keys_rcu - the rcu-walk form
	 * of the same walk.  This port holds no rcu and the key table is not
	 * published locklessly, so the substance is the same walk. */
	ieee80211_iter_keys(hw, vif, iter, iter_data);
}

void
ieee80211_get_key_rx_seq(struct ieee80211_key_conf *keyconf, int tid,
    struct ieee80211_key_seq *seq)
{
	struct lkpi80211_key_entry *e;

	/*
	 * [LNX] net/mac80211/key.c:ieee80211_get_key_rx_seq reads the key's own
	 * per-TID receive sequence.  This port's receive IV checking is
	 * net80211's (the bridge's), so the per-key sequence is never advanced
	 * here and the read answers the key's recorded (initial) value; the
	 * shape - which arm each cipher fills, and the tid range each accepts -
	 * is the interface's, so a caller sees the same contract either way.
	 */
	if (keyconf == NULL || seq == NULL)
		return;
	memset(seq, 0, sizeof(*seq));
	e = lkpi80211_key_find_conf(keyconf);
	if (e == NULL)
		return;
	switch (keyconf->cipher) {
	case WLAN_CIPHER_SUITE_TKIP:
		if (tid < 0 || tid >= IEEE80211_NUM_TIDS)
			return;
		seq->tkip.iv32 = e->rx.tkip[tid].iv32;
		seq->tkip.iv16 = e->rx.tkip[tid].iv16;
		break;
	case WLAN_CIPHER_SUITE_CCMP:
	case WLAN_CIPHER_SUITE_CCMP_256:
		if (tid < -1 || tid >= IEEE80211_NUM_TIDS)
			return;
		memcpy(seq->ccmp.pn,
		    e->rx.pn[tid < 0 ? IEEE80211_NUM_TIDS : tid],
		    IEEE80211_CCMP_PN_LEN);
		break;
	case WLAN_CIPHER_SUITE_GCMP:
	case WLAN_CIPHER_SUITE_GCMP_256:
		if (tid < -1 || tid >= IEEE80211_NUM_TIDS)
			return;
		memcpy(seq->gcmp.pn,
		    e->rx.pn[tid < 0 ? IEEE80211_NUM_TIDS : tid],
		    IEEE80211_GCMP_PN_LEN);
		break;
	default:
		break;
	}
}

void
ieee80211_key_mic_failure(struct ieee80211_key_conf *keyconf)
{
	struct lkpi80211_key_entry *e = lkpi80211_key_find_conf(keyconf);

	/*
	 * [LNX] net/mac80211/key.c:ieee80211_key_mic_failure - the interface
	 * counts a Michael integrity failure on the key.  The counter lives on
	 * this port's key record; a read of it is the same read the interface
	 * would answer.
	 */
	if (e != NULL)
		e->icverrors++;
}

void
ieee80211_key_replay(struct ieee80211_key_conf *keyconf)
{
	struct lkpi80211_key_entry *e = lkpi80211_key_find_conf(keyconf);

	/* [LNX] net/mac80211/key.c:ieee80211_key_replay - the replay counter on
	 * the key, kept the same way. */
	if (e != NULL)
		e->replays++;
}

/* ------------------------------------------------------------------ */
/* the rate-control algorithm registry                                 */
/* ------------------------------------------------------------------ */

int
ieee80211_rate_control_register(const struct rate_control_ops *ops)
{
	unsigned int i;

	/*
	 * [LNX] net/mac80211/rate.c:ieee80211_rate_control_register.  The
	 * interface refuses an unnamed algorithm and a duplicate name and
	 * remembers the rest; the registry here is fixed-size, so a full one
	 * answers the same -ENOMEM the interface answers when its allocation
	 * fails.
	 */
	if (ops == NULL || ops->name == NULL)
		return -EINVAL;
	for (i = 0; i < CONFIG_LKPI80211_MAX_RC; i++) {
		if (lkpi80211_rc_ops[i] != NULL &&
		    strcmp(lkpi80211_rc_ops[i]->name, ops->name) == 0)
			return -EALREADY;
	}
	for (i = 0; i < CONFIG_LKPI80211_MAX_RC; i++) {
		if (lkpi80211_rc_ops[i] == NULL) {
			lkpi80211_rc_ops[i] = ops;
			lkpi_printf(ULOG_INFO_LEVEL, "lkpi80211: rate control '%s' registered\n",
			    ops->name);
			return 0;
		}
	}
	lkpi_printf(ULOG_WARNING_LEVEL, "lkpi80211: rate-control registry full\n");
	return -ENOMEM;
}

void
ieee80211_rate_control_unregister(const struct rate_control_ops *ops)
{
	unsigned int i;

	/* [LNX] net/mac80211/rate.c:ieee80211_rate_control_unregister */
	for (i = 0; i < CONFIG_LKPI80211_MAX_RC; i++) {
		if (lkpi80211_rc_ops[i] == ops) {
			lkpi80211_rc_ops[i] = NULL;
			return;
		}
	}
}

/* ------------------------------------------------------------------ */
/* queue family (driver: core.c:5119 stop / :5139 wake)                 */
/* ------------------------------------------------------------------ */

/*
 * The deferred delivery of the driver's wake.  It runs on the system work
 * queue, i.e. in a thread context that may take the port serializer and the
 * bridge's locks; the wake itself (ieee80211_wake_queues) runs in the driver's
 * transmit completion and only schedules this.
 */
static void
tx_kick_one(struct ieee80211_hw *hw, struct ieee80211_txq *txq, void *arg)
{
	struct lkpi80211_hw_ctx *ctx = LKPI80211_CTX(hw);

	(void)arg;
	if (ctx->ops != NULL && ctx->ops->wake_tx_queue != NULL)
		ctx->ops->wake_tx_queue(hw, txq);
}

void
lkpi80211_tx_kick_pending(struct ieee80211_hw *hw)
{

	if (hw == NULL)
		return;
	lkpi_txq_kick_pending(hw, tx_kick_one, NULL);
}

static void
lkpi80211_tx_kick_work(struct work_struct *w)
{
	struct lkpi80211_hw_ctx *ctx =
	    container_of(w, struct lkpi80211_hw_ctx, tx_kick_work);

	lkpi80211_tx_kick_pending(&ctx->hw);
}

static void
lkpi80211_tx_wake_work(struct work_struct *w)
{
	struct lkpi80211_hw_ctx *ctx =
	    container_of(w, struct lkpi80211_hw_ctx, tx_wake_work);

	ctx->tx_wakes++;
	/* first the queues that still hold frames: a refusal parks frames in
	 * the txq engine and only a driver drain can move them, so the wake
	 * path is where a refused stream restarts (the bridge wake below only
	 * re-offers the one frame the bridge itself is holding) */
	lkpi80211_tx_kick_pending(&ctx->hw);
	if (ctx->tx_wake_cb != NULL)
		ctx->tx_wake_cb(ctx->tx_wake_arg);
}

void
ieee80211_stop_queues(struct ieee80211_hw *hw)
{

	if (hw != NULL)
		LKPI80211_CTX(hw)->queue_stopped = 0xffffffffu;
}

void
ieee80211_wake_queues(struct ieee80211_hw *hw)
{
	struct lkpi80211_hw_ctx *ctx;

	if (hw == NULL)
		return;
	ctx = LKPI80211_CTX(hw);
	/*
	 * The driver's own "is the tx path open" switch is this queue state
	 * (_tx_stopped rides the pair in rtl8xxxu).  Clearing it is only half
	 * of the pair: the frames the stop held back are the bridge's, so the
	 * port's registered wake has to reach them, and it cannot run here -
	 * this call comes from the driver's transmit completion (the USB drain
	 * thread), which holds the driver's lock and must not enter the bridge.
	 * Deferring it to the system queue is the same shape the receive path
	 * uses for its own completion; a wake raised while that work is still
	 * queued is coalesced by the work's pending flag.
	 */
	ctx->queue_stopped = 0;
	(void)lkpi_queue_work(lkpi_system_wq, &ctx->tx_wake_work);
}

/*
 * A wake the transmit completion asks for on its own behalf.  The driver's
 * transmit path on this port never stops its queues (rtw88's USB path has no
 * stop/wake pair), so the only thing a completion can reuse is the wake that
 * already exists: the deferred work above, whose body calls the port's
 * registered wake.  Queueing it from the completion is what turns a refused
 * frame back into a sent one; a request raised while the work is already
 * queued is coalesced by the work's own pending flag, and the worker clears
 * that flag before it runs, so a request raised during the body is not lost.
 *
 * Drivers that never registered a wake have nothing to reopen, and this says
 * so by doing nothing (the callers hold no lock this could deadlock on: it
 * only touches the work queue).
 */
void
lkpi80211_tx_wake_defer(struct ieee80211_hw *hw)
{
	struct lkpi80211_hw_ctx *ctx;

	if (hw == NULL)
		return;
	ctx = LKPI80211_CTX(hw);
	if (ctx->tx_wake_cb == NULL || lkpi_system_wq == NULL)
		return;
	(void)lkpi_queue_work(lkpi_system_wq, &ctx->tx_wake_work);
}

/*
 * A seam gate refusal asks for the drain half alone.  It must not reuse
 * tx_wake_defer(): that work also re-offers the frame the bridge is holding,
 * and while the gate stays shut (the USB backlog is still at its cap) that
 * retry refuses again and re-arms itself - the 2026-11-06 P0b wake storm.
 * Here only the queues that still hold frames are kicked, so a refusal costs
 * one drain attempt and the bridge's pending frame waits for the completion
 * that will actually reopen the gate.
 */
void
lkpi80211_tx_kick_defer(struct ieee80211_hw *hw)
{
	struct lkpi80211_hw_ctx *ctx;

	if (hw == NULL)
		return;
	ctx = LKPI80211_CTX(hw);
	if (lkpi_system_wq == NULL)
		return;
	(void)lkpi_queue_work(lkpi_system_wq, &ctx->tx_kick_work);
}

void
ieee80211_handle_wake_tx_queue(struct ieee80211_hw *hw,
    struct ieee80211_txq *txq)
{
	struct lkpi80211_hw_ctx *ctx;
	struct ieee80211_tx_control control;
	struct sk_buff *skb;
	u8 ac;

	if (hw == NULL || txq == NULL)
		return;
	ctx = LKPI80211_CTX(hw);
	/*
	 * This is the driver's wake_tx_queue op, reached from this port's own
	 * enqueue path (lkpi80211_tx), NOT from the driver's queue wake.  The
	 * pre-fix code cleared the stop here; that reopened a queue the driver
	 * had just closed - rtl8xxxu had stopped at its tx-urb low water, the
	 * next frame went down anyway and the pool ran dry (the board's
	 * "Unable to allocate tx urb").  A stopped queue stays stopped until
	 * the driver clears it in ieee80211_wake_queues above; the frame that
	 * was enqueued waits in its txq for that wake.
	 */
	if (ctx->queue_stopped != 0)
		return;
	if (ctx->ops->tx == NULL)
		return;
	/*
	 * The default wake handler (upstream util.c:ieee80211_handle_wake_tx_queue):
	 * schedule the queue that woke, then drain whatever the round hands out
	 * into the driver's own transmit entry.  A driver that points its
	 * wake_tx_queue op here (rtl8xxxu core.c:7599) therefore needs no txq
	 * code of its own, and a port whose bridge hands frames straight to
	 * .tx (this one's, today) sees an empty drain and no change.
	 */
	ac = txq->ac;
	ieee80211_txq_schedule_start(hw, ac);
	ieee80211_schedule_txq(hw, txq);
	while ((txq = ieee80211_next_txq(hw, ac)) != NULL) {
		control.sta = txq->sta;
		/* a stop raised by the frame just handed down leaves the rest
		 * of the queue where it is; the driver's wake re-enters here */
		while (ctx->queue_stopped == 0 &&
		    (skb = ieee80211_tx_dequeue(hw, txq)) != NULL)
			ctx->ops->tx(hw, &control, skb);
		ieee80211_return_txq(hw, txq, false);
	}
	ieee80211_txq_schedule_end(hw, ac);
}

/*
 * The bridge asks this before it hands the driver another frame (the seam's
 * queue_ready): nonzero means the driver's transmit queue is stopped and the
 * bridge must keep the frame in its own send queue until the wake above.
 */
int
lkpi80211_tx_queue_stopped(struct ieee80211_hw *hw)
{

	return hw != NULL && LKPI80211_CTX(hw)->queue_stopped != 0;
}

/*
 * The port's wake registration: the adapter's bridge wake is delivered from
 * lkpi80211_tx_wake_work, i.e. in a context the bridge serializer can be taken
 * from.  A port that never registers one leaves the wake as a counter only.
 */
void
lkpi80211_set_tx_wake_cb(struct ieee80211_hw *hw, void (*cb)(void *), void *arg)
{
	struct lkpi80211_hw_ctx *ctx;

	if (hw == NULL)
		return;
	ctx = LKPI80211_CTX(hw);
	ctx->tx_wake_cb = cb;
	ctx->tx_wake_arg = arg;
}

/* ------------------------------------------------------------------ */
/* aggregation registration                                             */
/* ------------------------------------------------------------------ */

void
lkpi80211_set_ba_cbs(int (*start)(struct ieee80211_sta *sta, u16 tid,
    u16 timeout), void (*stop)(const u8 *ra, u16 tid))
{
	ba_start_cb = start;
	ba_stop_cb = stop;
}

/* ------------------------------------------------------------------ */
/* aggregation / AP-mode stubs (N3: compile + call order, no function)  */
/* ------------------------------------------------------------------ */

int
ieee80211_start_tx_ba_session(struct ieee80211_sta *sta, u16 tid, u16 timeout)
{

	/*
	 * A port with a block-ack state machine registers one and this entry
	 * forwards to it: the return value is the state machine's (0 accepted,
	 * -EINVAL refused), exactly what the driver's rtw_txq_ba_iter() reads
	 * to decide whether to block the TID.  A port without one keeps the
	 * honest -EOPNOTSUPP refusal (the caller falls back).
	 */
	if (ba_start_cb == NULL)
		return -EOPNOTSUPP;
	return ba_start_cb(sta, tid, timeout);
}

void
ieee80211_stop_tx_ba_cb_irqsafe(struct ieee80211_vif *vif, const u8 *ra, u16 tid)
{

	(void)vif;
	if (ba_stop_cb != NULL)
		ba_stop_cb(ra, tid);
}

void
ieee80211_csa_finish(struct ieee80211_vif *vif, unsigned int link_id)
{

	(void)vif;
	(void)link_id;
}

/* ------------------------------------------------------------------ */
/* beacon family (AP mode is a declared non-goal; the calls must answer) */
/* ------------------------------------------------------------------ */

struct sk_buff *
ieee80211_beacon_get(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
    unsigned int link_id)
{

	return ieee80211_beacon_get_tim(hw, vif, NULL, NULL, link_id);
}

bool
ieee80211_beacon_cntdwn_is_complete(struct ieee80211_vif *vif,
    unsigned int link_id)
{

	(void)vif;
	(void)link_id;
	return false;
}

/* ------------------------------------------------------------------ */
/* chanctx emulation (the four inline helpers the driver points at)     */
/* ------------------------------------------------------------------ */

int
ieee80211_emulate_add_chanctx(struct ieee80211_hw *hw,
    struct ieee80211_chanctx_conf *ctx)
{
	struct lkpi80211_hw_ctx *h;

	if (hw == NULL || ctx == NULL)
		return -EINVAL;
	h = LKPI80211_CTX(hw);
	if (h->have_chanctx)
		return -EBUSY;		/* one channel context per hw */
	h->chanctx = *ctx;
	h->have_chanctx = 1;
	return 0;
}

void
ieee80211_emulate_remove_chanctx(struct ieee80211_hw *hw,
    struct ieee80211_chanctx_conf *ctx)
{
	struct lkpi80211_hw_ctx *h;

	(void)ctx;
	if (hw == NULL)
		return;
	h = LKPI80211_CTX(hw);
	memset(&h->chanctx, 0, sizeof(h->chanctx));
	h->have_chanctx = 0;
}

void
ieee80211_emulate_change_chanctx(struct ieee80211_hw *hw,
    struct ieee80211_chanctx_conf *ctx, u32 changed)
{
	struct lkpi80211_hw_ctx *h;

	if (hw == NULL || ctx == NULL)
		return;
	h = LKPI80211_CTX(hw);
	if (!h->have_chanctx) {
		lkpi_printf(ULOG_INFO_LEVEL, "lkpi80211: change_chanctx with none assigned\n");
		return;
	}
	h->chanctx = *ctx;
	(void)changed;
}

int
ieee80211_emulate_switch_vif_chanctx(struct ieee80211_hw *hw,
    struct ieee80211_vif_chanctx_switch *vifs, int n_vifs,
    enum ieee80211_chanctx_switch_mode mode)
{
	struct lkpi80211_hw_ctx *h;
	int i;

	(void)mode;
	if (hw == NULL || vifs == NULL || n_vifs <= 0)
		return -EINVAL;
	h = LKPI80211_CTX(hw);
	for (i = 0; i < n_vifs; i++) {
		if (vifs[i].vif == NULL || vifs[i].new_ctx == NULL)
			return -EINVAL;
		vifs[i].vif->bss_conf.chanctx_conf = vifs[i].new_ctx;
	}
	if (n_vifs > 0)
		h->chanctx = *vifs[0].new_ctx;
	h->have_chanctx = 1;
	return 0;
}

/* ------------------------------------------------------------------ */
/* the rate table (driver: core.c:4878 cfg80211_calculate_bitrate)      */
/* ------------------------------------------------------------------ */

/*
 * Legacy and HT rates in kbps, indexed by the rate's hardware index. The table
 * is the 2.4 GHz MCS/legacy set this chip reports; the values are the standard
 * per-rate bitrates (802.11-2020 clause 17/19), not measurements. A rate index
 * outside the table answers 0 ("unknown"), which the caller treats as no
 * reported rate.
 */
static const u32 lkpi80211_bitrates[] = {
	10, 20, 55, 110,			/* CCK 1/2/5.5/11 Mbps */
	60, 90, 120, 180, 240, 360, 480, 540,	/* OFDM 6..54 Mbps */
	65, 130, 195, 260, 390, 520, 585, 650,	/* HT MCS0..7, 1 stream */
	130, 260, 390, 520, 780, 1040, 1170, 1300,	/* HT MCS8..15 */
	135, 270, 405, 540, 810, 1080, 1215, 1350,	/* HT MCS0..7, 40 MHz */
};

u32
cfg80211_calculate_bitrate(struct rate_info *rate)
{
	u32 idx;

	if (rate == NULL)
		return 0;
	/* the driver fills mcs/flags and asks back for the bitrate: the
	 * MCS-with-HT form is indexed after the 12 legacy entries */
	if ((rate->flags & RATE_INFO_FLAGS_MCS) != 0)
		idx = 12u + (u32)rate->mcs;
	else
		idx = (u32)rate->legacy;
	if (idx >= sizeof(lkpi80211_bitrates) / sizeof(lkpi80211_bitrates[0]))
		return 0;
	return lkpi80211_bitrates[idx];
}

/* ------------------------------------------------------------------ */
/* the vif/sta drivers' private areas                                  */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* downward helpers: the bridge drives the driver through these        */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* the op census: which driver entry points this run actually reached  */
/* ------------------------------------------------------------------ */

/*
 * A "the mode is supported" claim is only worth something if the mode's
 * driver contract was actually exercised.  Every downward entry point the
 * platform drives counts one call here, and the daemon prints the table on
 * SIGUSR1 next to the bridge counters.  The contract matrix names, per vif
 * type, the entries a mode must reach; a gate compares the printed table
 * against it, so a silently dead op shows up as a zero instead of as prose.
 */
enum lkpi_ops_id {
	LKPI_OP_START, LKPI_OP_STOP, LKPI_OP_CONFIG_CHANNEL,
	LKPI_OP_CHANCTX_USE, LKPI_OP_CHANCTX_RELEASE,
	LKPI_OP_SCAN_START, LKPI_OP_SCAN_COMPLETE,
	LKPI_OP_HAS_HW_SCAN, LKPI_OP_HW_SCAN, LKPI_OP_HW_SCAN_CANCEL,
	LKPI_OP_FILTER, LKPI_OP_SET_MONITOR,
	LKPI_OP_VIF_ADD, LKPI_OP_VIF_REMOVE,
	LKPI_OP_START_AP, LKPI_OP_STOP_AP, LKPI_OP_CONF_TX,
	LKPI_OP_BSS_CHANGED, LKPI_OP_KEY, LKPI_OP_TX,
	LKPI_OP_AMPDU_ACTION, LKPI_OP_TXQ,
	LKPI_OP_STA_ADD, LKPI_OP_STA_CAPS, LKPI_OP_STA_ASSOC,
	LKPI_OP_STA_AUTHORIZED, LKPI_OP_STA_DEAUTHORIZED, LKPI_OP_STA_REMOVE,
	LKPI_OP_STA_FREE,
	LKPI_OP_MAX
};

static const char *const lkpi_ops_names[LKPI_OP_MAX] = {
	"start", "stop", "config_channel",
	"chanctx_use", "chanctx_release",
	"scan_start", "scan_complete",
	"has_hw_scan", "hw_scan", "hw_scan_cancel",
	"filter", "set_monitor",
	"vif_add", "vif_remove",
	"start_ap", "stop_ap", "conf_tx",
	"bss_changed", "key", "tx",
	"ampdu_action", "txq",
	"sta_add", "sta_caps", "sta_assoc",
	"sta_authorized", "sta_deauthorized", "sta_remove",
	"sta_free"
};

static unsigned long lkpi_ops_calls[LKPI_OP_MAX];

#define LKPI_OP_TICK(id) \
	__atomic_add_fetch(&lkpi_ops_calls[LKPI_OP_##id], 1, __ATOMIC_RELAXED)

/*
 * Transmit handoff spans (diagnostic, printed with the ops table on SIGUSR1).
 * The frame's own latency histogram starts at the bridge entry; these spans
 * say where inside lkpi80211_tx() the time goes: the txq enqueue (the engine
 * lock), the schedule step, and the driver's wake_tx_queue op.  Two clock
 * reads per frame; printed only, never in a decision.
 */
static u64 lkpi_tx_dbg_n;
static u64 lkpi_tx_dbg_enq_sum, lkpi_tx_dbg_enq_max;
static u64 lkpi_tx_dbg_sched_sum, lkpi_tx_dbg_sched_max;
static u64 lkpi_tx_dbg_wake_sum, lkpi_tx_dbg_wake_max;

static void
lkpi80211_tx_span_dump(void)
{
	u64 n = lkpi_tx_dbg_n;

	lkpi_printf(ULOG_INFO_LEVEL, "txspan n=%llu enq_avg_us=%llu "
	    "enq_max_us=%llu sched_avg_us=%llu sched_max_us=%llu "
	    "wake_avg_us=%llu wake_max_us=%llu\n",
	    (unsigned long long)n,
	    (unsigned long long)(n != 0 ? lkpi_tx_dbg_enq_sum / n / 1000u : 0),
	    (unsigned long long)(lkpi_tx_dbg_enq_max / 1000u),
	    (unsigned long long)(n != 0 ? lkpi_tx_dbg_sched_sum / n / 1000u : 0),
	    (unsigned long long)(lkpi_tx_dbg_sched_max / 1000u),
	    (unsigned long long)(n != 0 ? lkpi_tx_dbg_wake_sum / n / 1000u : 0),
	    (unsigned long long)(lkpi_tx_dbg_wake_max / 1000u));
	lkpi_tx_dbg_n = 0;
	lkpi_tx_dbg_enq_sum = lkpi_tx_dbg_enq_max = 0;
	lkpi_tx_dbg_sched_sum = lkpi_tx_dbg_sched_max = 0;
	lkpi_tx_dbg_wake_sum = lkpi_tx_dbg_wake_max = 0;
}

void
lkpi80211_ops_census_dump(void)
{
	unsigned int i;

	/*
	 * One line per entry point, in the daemon's log: a gate compares this
	 * table with the contract matrix's per-mode "must reach" list.  Printed
	 * on SIGUSR1 (and at shutdown), never in the frame path.
	 */
	for (i = 0; i < LKPI_OP_MAX; i++)
		lkpi_printf(ULOG_INFO_LEVEL, "ops-census: %s=%lu\n",
		    lkpi_ops_names[i],
		    __atomic_load_n(&lkpi_ops_calls[i], __ATOMIC_RELAXED));
	lkpi80211_tx_span_dump();
	lkpi80211_tx_probe_dump();
}

int
lkpi80211_drv_start(struct ieee80211_hw *hw)
{
	LKPI_OP_TICK(START);
	struct lkpi80211_hw_ctx *ctx;

	if (hw == NULL)
		return -EINVAL;
	ctx = LKPI80211_CTX(hw);
	if (ctx->ops->start == NULL)
		return -EOPNOTSUPP;
	return ctx->ops->start(hw);
}

void
lkpi80211_drv_stop(struct ieee80211_hw *hw, bool suspend)
{
	LKPI_OP_TICK(STOP);
	struct lkpi80211_hw_ctx *ctx;

	if (hw == NULL)
		return;
	ctx = LKPI80211_CTX(hw);
	if (ctx->ops->stop != NULL)
		ctx->ops->stop(hw, suspend);
}

int
lkpi80211_drv_config_channel(struct ieee80211_hw *hw, u32 freq, u8 hw_value,
    u8 band, u8 width, u32 center_freq1)
{
	LKPI_OP_TICK(CONFIG_CHANNEL);
	struct lkpi80211_hw_ctx *ctx;

	if (hw == NULL)
		return -EINVAL;
	ctx = LKPI80211_CTX(hw);
	/* the channel descriptor the driver reads back through
	 * hw->conf.chandef (core.c:1217 hw_value, :1240 center_freq1, :1219
	 * width, :4757 band) */
	ctx->chan.center_freq = freq;
	ctx->chan.hw_value = hw_value;
	ctx->chan.band = (enum nl80211_band)band;
	ctx->hw.conf.chandef.chan = &ctx->chan;
	ctx->hw.conf.chandef.width = (enum nl80211_chan_width)width;
	ctx->hw.conf.chandef.center_freq1 = center_freq1;
	if (ctx->ops->config == NULL)
		return 0;
#if defined(LKPI_JOIN_TRACE)
	lkpi_printf(ULOG_ERROR_LEVEL, "lkpi80211: config begin %u MHz\n",
	    (unsigned)freq);
	{
		int rc = ctx->ops->config(hw, 0, IEEE80211_CONF_CHANGE_CHANNEL);

		lkpi_printf(ULOG_ERROR_LEVEL, "lkpi80211: config rc=%d\n", rc);
		return rc;
	}
#else
	return ctx->ops->config(hw, 0, IEEE80211_CONF_CHANGE_CHANNEL);
#endif
}

/*
 * The channel context a connection runs on.  mac80211 reserves one when an
 * interface starts using a channel (ieee80211_vif_use_channel, reached from
 * ieee80211_prep_connection before the peer's station is uploaded) and hands it
 * to the driver: ops->add_chanctx lets the driver allocate its own PHY context
 * and keep the handle in ctx->drv_priv, ops->assign_vif_chanctx binds the
 * interface to it, and the interface records the binding on the link
 * (bss_conf.chanctx_conf).  A driver reads that binding back before it can say
 * anything about a peer - the AC 7260's station upload refuses outright without
 * it (WARN_ON(!mvmvif->link[link_id]->phy_ctxt) then -EINVAL,
 * mvm/mac80211.c:4008-4012; measured on the board 2026-10-13, where the peer
 * registration this round added came back as "sta add refused (-22)").
 *
 * So the substitute drives the same lifecycle at the same moment: the seam
 * calls this where the bridge points the radio at the connection's channel.
 */
int
lkpi80211_drv_chanctx_use(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
    u32 freq, u8 hw_value, u8 band, u8 width)
{
	LKPI_OP_TICK(CHANCTX_USE);
	struct lkpi80211_hw_ctx *ctx;
	int ret;

	if (hw == NULL || vif == NULL || freq == 0)
		return -EINVAL;
	ctx = LKPI80211_CTX(hw);
	if ((unsigned int)hw->chanctx_data_size > sizeof(ctx->chanctx_priv)) {
		lkpi_printf(ULOG_ERROR_LEVEL,
		    "lkpi80211: the driver declares %d bytes of channel-context private data, more than the %u this face holds\n",
		    hw->chanctx_data_size, (unsigned int)sizeof(ctx->chanctx_priv));
		return -ENOSPC;
	}
	ctx->chan.center_freq = freq;
	ctx->chan.hw_value = hw_value;
	ctx->chan.band = (enum nl80211_band)band;
	ctx->chanctx.def.chan = &ctx->chan;
	ctx->chanctx.def.width = (enum nl80211_chan_width)width;
	ctx->chanctx.def.center_freq1 = freq;
	ctx->chanctx.min_def = ctx->chanctx.def;

	if (!ctx->have_chanctx) {
		if (ctx->ops->add_chanctx != NULL) {
#if defined(LKPI_JOIN_TRACE)
			lkpi_printf(ULOG_ERROR_LEVEL,
			    "lkpi80211: add_chanctx begin %u MHz\n",
			    (unsigned)freq);
#endif
			ret = ctx->ops->add_chanctx(hw, &ctx->chanctx);
#if defined(LKPI_JOIN_TRACE)
			lkpi_printf(ULOG_ERROR_LEVEL,
			    "lkpi80211: add_chanctx rc=%d\n", ret);
#endif
			if (ret != 0) {
				lkpi_printf(ULOG_ERROR_LEVEL,
				    "lkpi80211: add_chanctx refused (%d)\n", ret);
				return ret;
			}
		}
		ctx->have_chanctx = 1;
		if (ctx->ops->assign_vif_chanctx != NULL) {
#if defined(LKPI_JOIN_TRACE)
			lkpi_printf(ULOG_ERROR_LEVEL,
			    "lkpi80211: assign_vif_chanctx begin\n");
#endif
			ret = ctx->ops->assign_vif_chanctx(hw, vif,
			    &vif->bss_conf, &ctx->chanctx);
#if defined(LKPI_JOIN_TRACE)
			lkpi_printf(ULOG_ERROR_LEVEL,
			    "lkpi80211: assign_vif_chanctx rc=%d\n", ret);
#endif
			if (ret != 0) {
				lkpi_printf(ULOG_ERROR_LEVEL,
				    "lkpi80211: assign_vif_chanctx refused (%d)\n",
				    ret);
				return ret;
			}
		}
		vif->bss_conf.chanctx_conf = &ctx->chanctx;
		/*
		 * The link's operating channel request, which the interface fills
		 * with the same binding (ieee80211_vif_use_channel sets
		 * link->conf->chanreq.oper).  A driver reads it off the vif when
		 * it programs a station - the AC 7260 takes the band from
		 * `vif->bss_conf.chanreq.oper.chan` while it builds the station
		 * command (mvm/sta.c:211), so a NULL there is a NULL dereference,
		 * not a refusal.
		 */
		vif->bss_conf.chanreq.oper = ctx->chanctx.def;
		return 0;
	}
	/* already assigned: a different channel is a change, the call mac80211
	 * makes when the interface moves (the same record, the same driver
	 * handle in its private tail) */
	if (ctx->ops->change_chanctx != NULL)
		ctx->ops->change_chanctx(hw, &ctx->chanctx,
		    IEEE80211_CHANCTX_CHANGE_CHANNEL);
	return 0;
}

/*
 * The release: unassign, then remove, the order the interface uses when an
 * interface stops using its channel (ieee80211_vif_release_channel).
 */
void
lkpi80211_drv_chanctx_release(struct ieee80211_hw *hw, struct ieee80211_vif *vif)
{
	LKPI_OP_TICK(CHANCTX_RELEASE);
	struct lkpi80211_hw_ctx *ctx;

	if (hw == NULL)
		return;
	ctx = LKPI80211_CTX(hw);
	if (!ctx->have_chanctx)
		return;
	if (vif != NULL && ctx->ops->unassign_vif_chanctx != NULL)
		ctx->ops->unassign_vif_chanctx(hw, vif, &vif->bss_conf,
		    &ctx->chanctx);
	if (vif != NULL)
		vif->bss_conf.chanctx_conf = NULL;
	if (ctx->ops->remove_chanctx != NULL)
		ctx->ops->remove_chanctx(hw, &ctx->chanctx);
	memset(&ctx->chanctx, 0, sizeof(ctx->chanctx));
	ctx->have_chanctx = 0;
}

int
lkpi80211_drv_scan_start(struct ieee80211_hw *hw)
{
	LKPI_OP_TICK(SCAN_START);
	struct lkpi80211_hw_ctx *ctx;

	if (hw == NULL)
		return -EINVAL;
	ctx = LKPI80211_CTX(hw);
	ctx->scanning = 1;
	if (ctx->ops->sw_scan_start == NULL)
		return -EOPNOTSUPP;
	/* the driver's signature carries the vif and the address; the scanning
	 * interface is the first one here */
	ctx->ops->sw_scan_start(hw, ctx->vifs[0],
	    ctx->vifs[0] != NULL ? ctx->vifs[0]->addr : NULL);
	return 0;
}

void
lkpi80211_drv_scan_complete(struct ieee80211_hw *hw)
{
	LKPI_OP_TICK(SCAN_COMPLETE);
	struct lkpi80211_hw_ctx *ctx;

	if (hw == NULL)
		return;
	ctx = LKPI80211_CTX(hw);
	if (ctx->ops->sw_scan_complete != NULL)
		ctx->ops->sw_scan_complete(hw, ctx->vifs[0]);
	ctx->scanning = 0;
}

/* ------------------------------------------------------------------ */
/* the hardware-scan route                                             */
/* ------------------------------------------------------------------ */

/*
 * A driver with ops->hw_scan and no ops->sw_scan_start has no software
 * fallback: the AC 7260's mvm ops table is exactly that shape
 * (mvm/mac80211.c:6367 has hw_scan/cancel_hw_scan and no sw_scan_start), so a
 * sweep on that line can only be a firmware one. The bridge asks this to pick
 * the route and then drives the driver through the three calls below.
 *
 * The request object is built here rather than in the bridge because it is
 * made of mac80211 types (the same division of labour the rest of this seam
 * follows). Its shape is the interface's: mac80211 allocates
 * `struct_size(req, req.channels, n_channels)` and fills n_channels/channels
 * from the cfg80211 request (net/mac80211/scan.c:780, ieee80211_prep_hw_scan
 * :379-445), and the AC 7260 sets IEEE80211_HW_SINGLE_SCAN_ON_ALL_BANDS
 * (mvm/mac80211.c:515), which is the branch that puts every channel of every
 * band in one request - so one call covers the bridge's whole channel set.
 *
 * A wildcard sweep is what the bridge wants (it is collecting every beacon),
 * so n_ssids stays 0 and no probe IEs are carried: the firmware then probes
 * with the broadcast SSID, which is the same air traffic a software sweep
 * produces from the bridge's side.
 */
#ifndef CONFIG_LKPI80211_MAX_HW_SCAN_CHANNELS
#define CONFIG_LKPI80211_MAX_HW_SCAN_CHANNELS	64
#endif

int
lkpi80211_drv_has_hw_scan(struct ieee80211_hw *hw)
{
	LKPI_OP_TICK(HAS_HW_SCAN);

	if (hw == NULL)
		return 0;
	return LKPI80211_CTX(hw)->ops->hw_scan != NULL;
}

int
lkpi80211_drv_hw_scan(struct ieee80211_hw *hw, const u32 *freqs,
    unsigned int n_freqs)
{
	LKPI_OP_TICK(HW_SCAN);
	struct lkpi80211_hw_ctx *ctx;
	struct ieee80211_scan_request *req;
	unsigned int i, n = 0;
	int rc;

	if (hw == NULL || freqs == NULL || n_freqs == 0)
		return -EINVAL;
	ctx = LKPI80211_CTX(hw);
	if (ctx->ops->hw_scan == NULL)
		return -EOPNOTSUPP;
	if (ctx->hw_scanning)
		return -EBUSY;
	if (n_freqs > CONFIG_LKPI80211_MAX_HW_SCAN_CHANNELS)
		n_freqs = CONFIG_LKPI80211_MAX_HW_SCAN_CHANNELS;

	req = kzalloc(struct_size(req, req.channels, n_freqs), GFP_KERNEL);
	if (req == NULL)
		return -ENOMEM;

	req->req.wiphy = ctx->hw.wiphy;
	req->req.wdev = ctx->vifs[0] != NULL ? &ctx->wdevs[0] : NULL;
	for (i = 0; i < n_freqs; i++) {
		struct ieee80211_channel *chan =
		    ieee80211_get_channel(ctx->hw.wiphy, (int)freqs[i]);

		/* a frequency the wiphy does not carry is not scannable here;
		 * dropping it keeps the request a subset of the bridge's set
		 * rather than a request the driver would refuse whole */
		if (chan == NULL)
			continue;
		req->req.channels[n++] = chan;
	}
	if (n == 0) {
		kfree(req);
		return -EINVAL;
	}
	req->req.n_channels = n;

	ctx->hw_scan_req = req;
	ctx->hw_scanning = 1;
	rc = ctx->ops->hw_scan(hw, ctx->vifs[0], req);
	if (rc != 0) {
		ctx->hw_scanning = 0;
		ctx->hw_scan_req = NULL;
		kfree(req);
	}
	return rc;
}

void
lkpi80211_drv_hw_scan_cancel(struct ieee80211_hw *hw)
{
	LKPI_OP_TICK(HW_SCAN_CANCEL);
	struct lkpi80211_hw_ctx *ctx;

	if (hw == NULL)
		return;
	ctx = LKPI80211_CTX(hw);
	if (ctx->ops->cancel_hw_scan != NULL && ctx->hw_scanning)
		ctx->ops->cancel_hw_scan(hw, ctx->vifs[0]);
	ctx->hw_scanning = 0;
	if (ctx->hw_scan_req != NULL) {
		kfree(ctx->hw_scan_req);
		ctx->hw_scan_req = NULL;
	}
}

/*
 * The deferred forward of a firmware scan's completion to the bridge.  It runs
 * on the system queue, one thread, so it is reached only after the async
 * handler that queued it returned and released the driver's mutex - which is
 * the whole point: the bridge's scan end walks back into the driver (the
 * receive filter), and that driver call takes the same mutex again.  Linux gets
 * the same property from ieee80211_queue_work(&local->hw, &local->scan_work).
 */
static void
lkpi80211_scan_complete_work(struct work_struct *w)
{
	struct lkpi80211_hw_ctx *ctx =
	    container_of(w, struct lkpi80211_hw_ctx, scan_complete_work);

	if (bridge_ops != NULL && bridge_ops->scan_complete != NULL)
		bridge_ops->scan_complete(&ctx->hw);
}

void
ieee80211_scan_completed(struct ieee80211_hw *hw, struct cfg80211_scan_info *info)
{
	struct lkpi80211_hw_ctx *ctx;
	int was_hw;

	/*
	 * [LNX] net/mac80211/scan.c:540: the driver's scan finished.  The
	 * interface sets its SCAN_COMPLETED/SCAN_ABORTED state and queues its
	 * scan work; the MLME that consumes the completion (net80211, on the
	 * bridge's side) is told through the bridge's own path, so what this
	 * port's substitute owns and can update is its own scan state: the
	 * scanning flag cleared, the aborted outcome recorded, and a count that
	 * makes the completion visible.  The driver calls this after its
	 * hardware sweep (mvm/scan.c:445,3260,3459,3506,3558).
	 *
	 * For a hardware scan this call is also the *only* way the bridge can
	 * learn the sweep ended - the bridge drove no channel walk to run out -
	 * so the completion is forwarded through the bridge ops.  A software
	 * scan's completion comes from the bridge's own walk, so the forward is
	 * made only when a firmware sweep was actually in flight; that keeps the
	 * three shipping software-scan lines' behaviour unchanged.
	 */
	if (hw == NULL)
		return;
	ctx = LKPI80211_CTX(hw);
	was_hw = ctx->hw_scanning;
	ctx->scanning = 0;
	ctx->hw_scanning = 0;
	ctx->scan_completions++;
	lkpi80211_scan_completions++;
	if (ctx->hw_scan_req != NULL) {
		kfree(ctx->hw_scan_req);
		ctx->hw_scan_req = NULL;
	}
	(void)info;
	if (!was_hw || bridge_ops == NULL || bridge_ops->scan_complete == NULL)
		return;
	/*
	 * The forward is a work, never a call: this function runs inside the
	 * driver's async handler with the driver's mutex held, and the MLME
	 * that consumes the completion re-enters the driver (the scan end
	 * changes the receive filter -> iwl_mvm_configure_filter takes
	 * mvm->mutex).  Calling the bridge here therefore deadlocks the
	 * non-recursive mutex against itself - measured on the board
	 * 2026-10-26: the join stopped at add_chanctx while the async worker
	 * owned mvm->mutex and waited on it from its own scan end.
	 * linuxkpi_core_init()'s queue is the executor; an image without one
	 * (no wireless world started) keeps the old inline shape.
	 */
	if (lkpi_system_wq == NULL ||
	    !lkpi_queue_work(lkpi_system_wq, &ctx->scan_complete_work))
		bridge_ops->scan_complete(hw);
}

/*
 * The driver's half of the two completion paths, for the board cases.  Read
 * beside the bridge's own counters they name the broken side without a
 * diagnostic boot: `completions=0` with a filled scan table is a completion
 * that never ran (a deferred handler without an executor), while
 * `completions>0` beside `scan=../0` is a forward the bridge did not take.
 */
void
lkpi80211_completion_counters(u32 *scan, u32 *tx)
{

	if (scan != NULL)
		*scan = lkpi80211_scan_completions;
	if (tx != NULL)
		*tx = lkpi80211_tx_completions;
}

/*
 * The receive path's boundary counters, for a boot whose bridge receive count
 * freezes.  in = frames the driver handed to ieee80211_rx_irqsafe; refused =
 * linearize refused them; frames = the receive worker delivered them to the
 * bridge; qlen = frames still queued.  Read beside the adapter's rx counter
 * (bulk-IN completions) they name the segment that stopped: adapter -> driver
 * (rx frozen), driver -> interface (in frozen while rx grows), or interface ->
 * bridge (in grows, frames frozen).
 */
/*
 * The transmit gate's state, and the wake that reopens it.  `stopped` is the
 * driver's own "is the tx path open" switch: when it is nonzero the enqueue
 * path hands frames to their txq and does not wake the driver, so a stop the
 * driver never followed with a wake leaves every frame in the engine - the
 * shape a board shows as "transmit stopped, nothing in flight, pool full".
 * `wakes` is how many times the deferred wake actually ran, so a stop without
 * a matching delivery is visible without a scope.
 */
void
lkpi80211_tx_gate_counters(u32 *stopped, u32 *wakes)
{
	struct lkpi80211_hw_ctx *ctx = lkpi_rx_ctx;

	if (ctx == NULL)
		ctx = lkpi_tx_ctx;
	if (ctx == NULL) {
		if (stopped != NULL)
			*stopped = 0xffffffffu;	/* no hw: say unknown */
		if (wakes != NULL)
			*wakes = 0;
		return;
	}
	if (stopped != NULL)
		*stopped = ctx->queue_stopped;
	if (wakes != NULL)
		*wakes = ctx->tx_wakes;
}

void
lkpi80211_rx_boundary_counters(u32 *in, u32 *refused, u32 *drops, u32 *frames, u32 *qlen)
{
	struct lkpi80211_hw_ctx *ctx = lkpi_rx_ctx;

	if (ctx == NULL) {
		if (in != NULL)
			*in = 0;
		if (refused != NULL)
			*refused = 0;
		if (drops != NULL)
			*drops = 0;
		if (frames != NULL)
			*frames = 0;
		if (qlen != NULL)
			*qlen = 0;
		return;
	}
	if (in != NULL)
		*in = ctx->rx_in;
	if (refused != NULL)
		*refused = ctx->rx_lin_refused;
	if (drops != NULL)
		*drops = (u32)ctx->rxq_drops;
	if (frames != NULL)
		*frames = ctx->rx_frames;
	if (qlen != NULL)
		/* the queue's length is read by the watchdog without the queue
		 * lock: one word, and a stale sample of a depth is the whole
		 * point of a liveness witness */
		*qlen = (u32)skb_queue_len(&ctx->rxq);
}

/*
 * The unacknowledged share of the completions above (IEEE80211_TX_STAT_ACK
 * clear).  A caller that reads it beside the total can tell a management frame
 * the air acknowledged from one the device gave up on: the first says the AP
 * owes an answer, the second says the frame never made it.
 */
/*
 * Frames the seam handed the driver whose completion has not come back yet:
 * the driver's own tx_queue plus whatever the transport below it still holds.
 * Saturation of this number is the only reason the seam has to refuse a data
 * frame for flow control rather than for memory (see the seam's gate).
 */
u32
lkpi80211_tx_inflight(void)
{
	u32 handed = lkpi80211_tx_handed;
	u32 done = lkpi80211_tx_completions;

	return handed > done ? handed - done : 0;
}

u32
lkpi80211_tx_failures(void)
{

	return lkpi80211_tx_unacked;
}

int
lkpi80211_drv_filter(struct ieee80211_hw *hw, u32 changed, u32 total)
{
	LKPI_OP_TICK(FILTER);
	struct lkpi80211_hw_ctx *ctx;
	unsigned int t = total;

	if (hw == NULL)
		return -EINVAL;
	ctx = LKPI80211_CTX(hw);
	if (ctx->ops->configure_filter != NULL) {
		ctx->ops->configure_filter(hw, changed, &t, 0);
		/* the driver may narrow the set (the mac80211 contract: what it
		 * kept comes back in the total) */
		ctx->filter_total = t;
		return 0;
	}
	return -EOPNOTSUPP;
}

/*
 * The monitor transition: the chip-wide receive filter a monitor role needs.
 * A monitor is not a driver interface on this port (the imported driver has no
 * monitor vif type and is not taught one); it is a receive-filter state on the
 * radio that already has its station port.  FIF_OTHER_BSS is what the driver's
 * configure_filter turns into the hardware's accept-all-addresses bit;
 * FIF_BCN_PRBRESP_PROMISC clears the BSSID filters so beacons and probe
 * responses from other BSSes are kept.  The other filter flags are deliberately
 * not requested: FIF_ALLMULTI would clear the default multicast bit on the way
 * back, FIF_FCSFAIL has no radiotap error path here, and control frames shorter
 * than a three-address header never leave this port.
 *
 * Order matters: the driver's start path rewrites the receive control register,
 * so the caller must apply this after ops->start has succeeded (and re-apply it
 * after every stop/start cycle).
 */
int
lkpi80211_drv_set_monitor(struct ieee80211_hw *hw, bool on)
{
	LKPI_OP_TICK(SET_MONITOR);
	struct lkpi80211_hw_ctx *ctx;
	u32 flags = FIF_OTHER_BSS | FIF_BCN_PRBRESP_PROMISC;
	int ret;

	if (hw == NULL)
		return -EINVAL;
	ctx = LKPI80211_CTX(hw);
	if (on)
		hw->conf.flags |= IEEE80211_CONF_MONITOR;
	else
		hw->conf.flags &= ~IEEE80211_CONF_MONITOR;
	ret = lkpi80211_drv_filter(hw, flags, on ? flags : 0);
	if (ret != 0) {
		lkpi_printf(ULOG_ERROR_LEVEL,
		    "lkpi80211: monitor filter %s failed (%d)\n",
		    on ? "on" : "off", ret);
		return ret;
	}
	if (ctx->ops->config != NULL)
		(void)ctx->ops->config(hw, 0, IEEE80211_CONF_CHANGE_MONITOR);
	lkpi_printf(ULOG_INFO_LEVEL, "lkpi80211: monitor %s\n",
	    on ? "on" : "off");
	return 0;
}

struct ieee80211_vif *
lkpi80211_drv_vif_add(struct ieee80211_hw *hw, u8 type, const u8 addr[6])
{
	LKPI_OP_TICK(VIF_ADD);
	struct lkpi80211_hw_ctx *ctx;
	struct ieee80211_vif *vif;
	unsigned int i;
	int ret;

	if (hw == NULL || addr == NULL)
		return NULL;
	ctx = LKPI80211_CTX(hw);
	for (i = 0; i < CONFIG_LKPI80211_MAX_VIFS; i++)
		if (ctx->vifs[i] == NULL)
			break;
	if (i == CONFIG_LKPI80211_MAX_VIFS) {
		lkpi_printf(ULOG_ERROR_LEVEL, "lkpi80211: vif table full\n");
		return NULL;
	}
	/* the vif area is the driver's size (hw->vif_data_size, set before
	 * register: core.c:7881) plus the addressing fields the substitute
	 * owns; zeroed, so the driver's drv_priv starts clean */
	vif = kzalloc(offsetof(struct ieee80211_vif, drv_priv) +
	    (size_t)hw->vif_data_size, GFP_KERNEL);
	if (vif == NULL)
		return NULL;
	vif->type = (enum nl80211_iftype)type;
	memcpy(vif->addr, addr, 6);
	vif->addr_valid = true;
	/*
	 * The default link's bookkeeping, the way the interface sets it up for
	 * every vif (link.c:ieee80211_link_init with link_id -1: the default
	 * link's conf IS the vif's own bss_conf and its link id is 0).  A
	 * driver's link-level handlers read it - rtw89's link_info_changed
	 * looks its own per-link record up by conf->link_id - and valid_links
	 * stays 0, which is what a non-MLO vif carries (mlme.c:6460-6465) and
	 * what ieee80211_vif_is_mld() answers from.
	 */
	vif->bss_conf.link_id = 0;
	vif->link_conf[0] = &vif->bss_conf;
	/*
	 * The default link's own address and its back-pointer to the vif, the
	 * other half of what the interface sets up for that link.  A driver that
	 * takes the interface reads the link address, not vif->addr: rtw89 copies
	 * it into its per-link record at add_interface (mac80211.c:137-138),
	 * pushes that to the address CAM as the source address (cam.c:874-879),
	 * and restores it from the same field after every sweep
	 * (core.c:7095-7096).  Left zero, the chip's own address filter matches
	 * nothing, so every unicast frame to this interface - an authentication
	 * response, an EAPOL key - is dropped in hardware.
	 */
	memcpy(vif->bss_conf.addr, vif->addr, 6);
	vif->bss_conf.vif = vif;
	/*
	 * The BSSID pointer every interface carries a value for
	 * (net/mac80211/iface.c:1919-1939).  A station's is the managed-mode
	 * BSSID, which starts zeroed and is filled in on association; an AP's
	 * is its own address.  Either way it is a valid pointer from the
	 * moment the vif exists, because drivers read it from add_interface
	 * onwards - rtl8xxxu's per-frame RSSI iterator compares it against the
	 * frame's BSSID on the very first receive.
	 */
	vif->bss_conf.bssid = ctx->vif_bssid[i];
	if (type == NL80211_IFTYPE_AP || type == NL80211_IFTYPE_AP_VLAN)
		memcpy(ctx->vif_bssid[i], vif->addr, ETH_ALEN);
	ctx->vifs[i] = vif;
	vif_hw_bind(vif, hw);
	/*
	 * The interface's own wireless_dev, which ieee80211_vif_to_wdev() hands
	 * back (the interface embeds one per sub-interface).  Only its wiphy and
	 * iftype are ever read on this line (the firmware debug-trigger match);
	 * netdev stays NULL, this port having no net_device per interface.
	 */
	memset(&ctx->wdevs[i], 0, sizeof(ctx->wdevs[i]));
	ctx->wdevs[i].wiphy = &ctx->wiphy;
	ctx->wdevs[i].iftype = (enum nl80211_iftype)type;
	memcpy(ctx->wdevs[i].address, vif->addr, ETH_ALEN);
	/*
	 * The interface's own txq before the driver hears about the interface:
	 * the driver's add_interface initializes its per-queue state through it
	 * (rtw89 mac80211.c:201 -> rtw89_core_txq_init(rtwdev, vif->txq), which
	 * answers a NULL queue by doing nothing).
	 */
	vif->txq = lkpi_txq_alloc(hw, vif, NULL, 0);
	/*
	 * The interface's own management queue - the one no station owns, which
	 * the interface sets up beside vif->txq (tx.c:1530-1535).  A bufferable
	 * management frame (a deauthentication, say) that a station does not own
	 * rides it, and the transmit path's txq selection below is where it is
	 * picked.
	 */
	vif->txq_mgmt = lkpi_txq_alloc(hw, vif, NULL, IEEE80211_NUM_TIDS);
	if (ctx->ops->add_interface != NULL) {
		ret = ctx->ops->add_interface(hw, vif);
		if (ret != 0) {
			lkpi_printf(ULOG_ERROR_LEVEL, "lkpi80211: add_interface refused (%d)\n", ret);
			ctx->vifs[i] = NULL;
			lkpi_txq_free(vif->txq);
			vif->txq = NULL;
			kfree(vif);
			return NULL;
		}
	}
	/* running from here on: the active-interface iteration may show it (the
	 * interface's own order, see vif_running above) */
	ctx->vif_running |= 1u << i;
	lkpi_printf(ULOG_INFO_LEVEL, "lkpi80211: vif added idx=%u type=%u priv=%u\n", i, type,
	    (unsigned)hw->vif_data_size);
	return vif;
}

void
lkpi80211_drv_vif_remove(struct ieee80211_hw *hw, struct ieee80211_vif *vif)
{
	LKPI_OP_TICK(VIF_REMOVE);
	struct lkpi80211_hw_ctx *ctx;
	unsigned int i;

	if (hw == NULL || vif == NULL)
		return;
	ctx = LKPI80211_CTX(hw);
	if (ctx->ops->remove_interface != NULL)
		ctx->ops->remove_interface(hw, vif);
	for (i = 0; i < CONFIG_LKPI80211_MAX_VIFS; i++)
		if (ctx->vifs[i] == vif) {
			ctx->vifs[i] = NULL;
			ctx->vif_running &= ~(1u << i);
			memset(&ctx->wdevs[i], 0, sizeof(ctx->wdevs[i]));
			vif_hw_unbind(vif);
			/* after remove_interface: the driver's teardown still
			 * reads the queues it initialized in add_interface */
			lkpi_txq_free_vif(vif);
			vif->txq = NULL;
			kfree(vif);
			return;
		}
	lkpi_printf(ULOG_ERROR_LEVEL, "lkpi80211: vif_remove of a foreign vif refused\n");
}

/*
 * The vif-wide half of a BSS change: the bits that describe the interface
 * rather than one of its links.  Upstream names the set in
 * net/mac80211/main.c:203-208 (ASSOC, IDLE, PS, IBSS, ARP_FILTER, SSID); this
 * face's enum carries the three of those the compiled drivers react to
 * (include/net/mac80211.h:150: ASSOC, PS, ARP_FILTER), and the drivers here
 * are never sent the other three.
 */
#define LKPI80211_VIF_CFG_FLAGS	(BSS_CHANGED_ASSOC | BSS_CHANGED_PS | \
				 BSS_CHANGED_ARP_FILTER)

/*
 * The AP start/stop dispatch.  Linux mac80211 calls drv_start_ap from
 * ieee80211_start_ap() when the access point BSS goes live (hostapd starting
 * the interface) and drv_stop_ap when it goes down.  The driver's start_ap is
 * where rtw88 sets the AP transmit state (ap_active, the TCR HGQMD bit) and
 * runs the RF calibration the AP's own channel needs - the station role
 * reaches the same calibration through mgd_prepare_tx before AUTH.  Without
 * the dispatch an AP runs with need_rfk still set, i.e. uncalibrated.
 */
int
lkpi80211_drv_start_ap(struct ieee80211_hw *hw, struct ieee80211_vif *vif)
{
	LKPI_OP_TICK(START_AP);
	struct lkpi80211_hw_ctx *ctx;

	if (hw == NULL || vif == NULL)
		return -EINVAL;
	ctx = LKPI80211_CTX(hw);
	if (ctx->ops->start_ap == NULL)
		return -EOPNOTSUPP;
	return ctx->ops->start_ap(hw, vif, &vif->bss_conf);
}

void
lkpi80211_drv_stop_ap(struct ieee80211_hw *hw, struct ieee80211_vif *vif)
{
	LKPI_OP_TICK(STOP_AP);
	struct lkpi80211_hw_ctx *ctx;

	if (hw == NULL || vif == NULL)
		return;
	ctx = LKPI80211_CTX(hw);
	if (ctx->ops->stop_ap != NULL)
		ctx->ops->stop_ap(hw, vif, &vif->bss_conf);
}

int
lkpi80211_drv_conf_tx(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
    u16 ac, const struct ieee80211_tx_queue_params *params)
{
	LKPI_OP_TICK(CONF_TX);
	struct lkpi80211_hw_ctx *ctx;

	if (hw == NULL || vif == NULL || params == NULL)
		return -EINVAL;
	ctx = LKPI80211_CTX(hw);
	if (ctx->ops->conf_tx == NULL)
		return -EOPNOTSUPP;
	return ctx->ops->conf_tx(hw, vif, 0, ac, params);
}

void
lkpi80211_drv_bss_changed(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
    u64 changed)
{
	LKPI_OP_TICK(BSS_CHANGED);
	struct lkpi80211_hw_ctx *ctx;
	u64 cfg = changed & (u64)LKPI80211_VIF_CFG_FLAGS;

	if (hw == NULL || vif == NULL || changed == 0)
		return;
	ctx = LKPI80211_CTX(hw);
	/*
	 * The dispatch the interface itself makes (main.c:238-254): the
	 * vif-wide bits go to vif_cfg_changed, everything else to
	 * link_info_changed with the vif's own bss_conf as the link, and a
	 * driver declaring the older bss_info_changed gets the whole mask as
	 * it always did.  The two families are not exclusive upstream - a
	 * driver that declares both is called twice - so neither is here; the
	 * drivers this port carries declare one family each (rtl8xxxu
	 * bss_info_changed, rtw89 vif_cfg_changed + link_info_changed).
	 */
	if (cfg != 0 && ctx->ops->vif_cfg_changed != NULL)
		ctx->ops->vif_cfg_changed(hw, vif, cfg);
	if ((changed & ~(u64)LKPI80211_VIF_CFG_FLAGS) != 0 &&
	    ctx->ops->link_info_changed != NULL)
		ctx->ops->link_info_changed(hw, vif, &vif->bss_conf,
		    changed & ~(u64)LKPI80211_VIF_CFG_FLAGS);
	if (ctx->ops->bss_info_changed != NULL)
		ctx->ops->bss_info_changed(hw, vif, &vif->bss_conf, changed);
}

int
lkpi80211_drv_key(struct ieee80211_hw *hw, enum set_key_cmd cmd,
    struct ieee80211_vif *vif, struct ieee80211_sta *sta,
    struct ieee80211_key_conf *key)
{
	LKPI_OP_TICK(KEY);
	struct ieee80211_key_conf *fwd;
	struct lkpi80211_key_entry *e;
	int ret;

	if (hw == NULL || vif == NULL || key == NULL)
		return -EINVAL;
	if (LKPI80211_CTX(hw)->ops->set_key == NULL)
		return -EOPNOTSUPP;
	/*
	 * Both commands name the same stable object.  SET_KEY records a copy and
	 * hands that copy to the driver; DISABLE_KEY resolves the record (by
	 * pointer first, then by identity) and hands the same copy back, because
	 * the caller's key_conf is short-lived and, for a clear, sparse - its
	 * hw_key_idx is zero, which would clear CAM slot 0 instead of the key's.
	 * A clear with no record is refused here rather than forwarded: there is
	 * no slot number to name.
	 */
	if (cmd == SET_KEY) {
		e = lkpi80211_key_install(hw, vif, sta, key);
		if (e == NULL)
			return -ENOMEM;
		fwd = e->conf;
	} else {
		e = lkpi80211_key_find_conf(key);
		if (e == NULL)
			e = lkpi80211_key_find_id(hw, vif, sta, key->keyidx,
			    (key->flags & IEEE80211_KEY_FLAG_PAIRWISE) != 0);
		if (e == NULL) {
			lkpi_printf(ULOG_WARNING_LEVEL,
			    "lkpi80211: no tracked key for DISABLE_KEY %d\n",
			    key->keyidx);
			return -ENOENT;
		}
		fwd = e->conf;
	}
	ret = LKPI80211_CTX(hw)->ops->set_key(hw, cmd, vif, sta, fwd);
	if (cmd == SET_KEY) {
		if (ret != 0)
			lkpi80211_key_release(e);	/* the driver refused it */
	} else if (ret == 0) {
		lkpi80211_key_release(e);
	} else {
		/*
		 * Keep the record on a refused clear: the driver may still have
		 * the CAM entry, and the record is the only thing that can name
		 * its slot for a retry.
		 */
		lkpi_printf(ULOG_WARNING_LEVEL,
		    "lkpi80211: DISABLE_KEY %d refused (%d); record kept\n",
		    key->keyidx, ret);
	}
	return ret;
}

/*
 * The headroom promise, checked where it is owed. Every frame handed to a
 * driver's tx op must carry hw->extra_tx_headroom bytes of headroom: that is
 * what mac80211 reserves per frame before the driver's tx runs
 * (net/mac80211/driver-ops.c:drv_tx over what ieee80211_alloc_tx_skb reserved).
 * A frame that arrives without it fails much later and much less legibly - the
 * driver's descriptor push is refused at the pool's headroom guard, at the far
 * end of the frame path - so the shortfall is named here once, at the near end,
 * with both numbers.
 */
static void
lkpi80211_tx_headroom_check(struct ieee80211_hw *hw, struct sk_buff *skb)
{
	static int latched;

	if (latched || hw->extra_tx_headroom == 0)
		return;
	if (skb_headroom(skb) >= hw->extra_tx_headroom)
		return;
	latched = 1;
	lkpi_printf(ULOG_INFO_LEVEL, "lkpi80211: tx frame has %u bytes of headroom, the driver "
	    "declared %u (its transmit descriptor push will be refused)\n",
	    skb_headroom(skb), hw->extra_tx_headroom);
}

/*
 * Transmit-endpoint split (UWIFI_TX_EP_SPLIT=<qsel>): the OpenBSD ugen lane
 * runs one synchronous transfer at a time per endpoint, so a second bulk OUT
 * endpoint is a second lane worker.  The rtw88 USB queue map sends TID0/3 to
 * the BE endpoint and TID4/5 to the VI endpoint, so marking half of the data
 * frames with a VI queue selects a different endpoint for them.  Validation
 * knob only: 0 (default) leaves every frame on the driver's own selection.
 */
int lkpi80211_tx_ep_split;

void
lkpi80211_drv_tx(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
    struct ieee80211_sta *sta, struct sk_buff *skb)
{
	LKPI_OP_TICK(TX);
	struct ieee80211_tx_control control = { 0 };
	struct lkpi80211_hw_ctx *ctx;

	if (hw == NULL || skb == NULL)
		return;
	if (lkpi80211_tx_ep_split != 0) {
		const struct ieee80211_hdr *hdr =
		    (const struct ieee80211_hdr *)skb->data;
		static unsigned int split_n;

		if (ieee80211_is_data(hdr->frame_control) &&
		    ((split_n++ & 1u) != 0u))
			skb->priority = (u32)lkpi80211_tx_ep_split;
	}
	ctx = LKPI80211_CTX(hw);
	if (ctx->ops->tx == NULL) {
		lkpi_skb_free(skb);
		return;
	}
	lkpi80211_tx_headroom_check(hw, skb);
	control.sta = sta;
	(void)vif;
	lkpi80211_tx_handed++;
	ctx->ops->tx(hw, &control, skb);
}

int
lkpi80211_drv_ampdu_action(struct ieee80211_hw *hw,
    struct ieee80211_vif *vif, struct ieee80211_ampdu_params *params)
{
	LKPI_OP_TICK(AMPDU_ACTION);
	struct lkpi80211_hw_ctx *ctx;

	if (hw == NULL || params == NULL)
		return -EINVAL;
	ctx = LKPI80211_CTX(hw);
	if (ctx->ops->ampdu_action == NULL)
		return -EOPNOTSUPP;
	return ctx->ops->ampdu_action(hw, vif, params);
}

/*
 * The transmit handoff mac80211 performs before a driver's own transmit entry:
 * the txq selection (net/mac80211/tx.c:1299-1355, ieee80211_get_txq) and, when
 * a queue owns the frame, the enqueue-and-wake pair (tx.c:1663-1687,
 * ieee80211_queue_skb).
 *
 * Why the selection has to exist at all: a driver that implements
 * .wake_tx_queue receives most of its frames through the txq abstraction, and
 * the AC 7260's driver enforces that contract from the other side - its
 * legacy .tx drops a management frame on a station vif outright
 * (third-party/iwlwifi/mvm/mac80211.c:845-853: management frames that a txq
 * did not deliver "shouldn't even happen").  The board showed the cost: with
 * every frame taking .tx, the authentication request was counted as handed
 * over and never completed - no transmit status ever came back, and no driver
 * message named why.
 *
 * This round transcribes the management branches of the selection - the ones
 * a station's authentication, association and probe frames take.  The data
 * branches (a station's per-TID queues, the interface's own queue) still ride
 * lkpi80211_drv_tx: that route is what the other drivers on this port were
 * brought up on, and moving them is a change with its own board work; the
 * boundary is recorded in the issue ledger rather than left silent.
 */
#ifndef LKPI_MGD_PREP
/*
 * The management-exchange preparation (mgd_prepare_tx) is called by the
 * station's .tx path before auth/assoc. It is a diagnostic build switch
 * because the driver's implementation may take its own runtime mutex and wait
 * on firmware/coex work; when the bridge calls .tx under its serializer, that
 * wait holds the serializer and stalls the receive path. Default on: the
 * shipped behavior is unchanged; a measurement arm can turn it off to isolate
 * its cost (the 8188/rtw89 images keep the default).
 */
#define LKPI_MGD_PREP 1
#endif

/*
 * The transmit-entry probe: for a bounded run of frames, six timestamps along
 * this entry plus the calling thread's own CPU clock, kept in a static ring and
 * printed with the ops census.  It answers "which statement inside the entry
 * costs the milliseconds the transport measures" without writing to stderr
 * while the window runs - a per-frame print costs more than the thing being
 * measured (that mistake was paid for once already).  Off unless the daemon
 * reads a "<skip>,<count>" specification from UWIFI_TX_PROBE: the first skip
 * frames are counted without touching a clock, then count consecutive frames
 * are stamped once each.
 *
 * The stamps bracket what is left of the prologue: the headroom guard, the
 * frame-control read, the queue selection, the driver's headroom check, and
 * the hand-over to the txq engine.  `prev_entry` is the previous *sampled*
 * frame's entry stamp, so a probe line also says whether the bridge called
 * back immediately or after a gap (that is how a wall outside the entry shows
 * up here).  A dump re-arms the probe for the next window.
 */
#define	LKPI_TX_PROBE_MAX	64
enum {
	LKPI_TXP_ENTRY = 0,
	LKPI_TXP_GATE,
	LKPI_TXP_FC,
	LKPI_TXP_SEL,
	LKPI_TXP_CHECK,
	LKPI_TXP_ENQ,
	LKPI_TXP_NSLOT
};

struct lkpi_tx_probe_frame {
	u64	t[LKPI_TXP_NSLOT];
	u64	cpu0;
	u64	cpu1;
	u64	prev_entry;
	u16	len;
	u8	seen;		/* reached the hand-over stamp */
};

static struct lkpi_tx_probe_frame lkpi_tx_probe[LKPI_TX_PROBE_MAX];
static unsigned int lkpi_tx_probe_slots;	/* 0: probe off */
static unsigned int lkpi_tx_probe_next;
static unsigned int lkpi_tx_probe_arm;		/* samples still to take */
static u64 lkpi_tx_probe_skip;			/* frames to count silently */
static u64 lkpi_tx_probe_seen;
static u64 lkpi_tx_probe_frames;
static u64 lkpi_tx_probe_prev_entry;

static struct lkpi_tx_probe_frame *
lkpi80211_tx_probe_frame(unsigned int len)
{
	struct lkpi_tx_probe_frame *f;
	u64 now;

	if (lkpi_tx_probe_slots == 0 || lkpi_tx_probe_arm == 0)
		return (NULL);
	if (lkpi_tx_probe_seen++ < lkpi_tx_probe_skip)
		return (NULL);
	f = &lkpi_tx_probe[lkpi_tx_probe_next % lkpi_tx_probe_slots];
	lkpi_tx_probe_next++;
	lkpi_tx_probe_arm--;
	memset(f, 0, sizeof(*f));
	now = lkpi_txlat_now_ns();
	f->prev_entry = lkpi_tx_probe_prev_entry;
	f->t[LKPI_TXP_ENTRY] = now;
	lkpi_tx_probe_prev_entry = now;
	f->cpu0 = lkpi_txlat_cpu_ns();
	f->len = (u16)(len > 0xffffu ? 0xffffu : len);
	lkpi_tx_probe_frames++;
	return (f);
}

static inline void
lkpi80211_tx_probe_stamp(struct lkpi_tx_probe_frame *f, unsigned int slot)
{

	if (f != NULL && slot < LKPI_TXP_NSLOT)
		f->t[slot] = lkpi_txlat_now_ns();
}

void
lkpi80211_tx_probe_config(const char *spec)
{
	unsigned long skip = 0, count = 0;
	int fields;

	if (spec == NULL || spec[0] == '\0')
		return;
	fields = sscanf(spec, "%lu,%lu", &skip, &count);
	if (fields == 0)
		return;
	if (fields == 1) {
		/* a bare count means "sample the next window immediately" */
		count = skip;
		skip = 0;
	}
	if (count == 0)
		return;
	if (count > LKPI_TX_PROBE_MAX)
		count = LKPI_TX_PROBE_MAX;
	memset(lkpi_tx_probe, 0, sizeof(lkpi_tx_probe));
	lkpi_tx_probe_slots = (unsigned int)count;
	lkpi_tx_probe_next = 0;
	lkpi_tx_probe_arm = (unsigned int)count;
	lkpi_tx_probe_skip = (u64)skip;
	lkpi_tx_probe_seen = 0;
	lkpi_tx_probe_frames = 0;
	lkpi_tx_probe_prev_entry = 0;
}

static void
lkpi80211_tx_probe_dump(void)
{
	unsigned int i, slot;
	u64 max[LKPI_TXP_NSLOT];

	if (lkpi_tx_probe_slots == 0)
		return;
	memset(max, 0, sizeof(max));
	for (i = 0; i < lkpi_tx_probe_slots; i++) {
		const struct lkpi_tx_probe_frame *f = &lkpi_tx_probe[i];
		u64 gap, cpu;

		if (f->t[LKPI_TXP_ENTRY] == 0)
			continue;
		gap = (f->prev_entry != 0 &&
		    f->t[LKPI_TXP_ENTRY] > f->prev_entry) ?
		    f->t[LKPI_TXP_ENTRY] - f->prev_entry : 0;
		cpu = (f->cpu1 != 0 && f->cpu1 > f->cpu0) ?
		    f->cpu1 - f->cpu0 : 0;
		lkpi_printf(ULOG_INFO_LEVEL,
		    "txprobe len=%u seen=%u gap_us=%llu entry_gate_us=%llu "
		    "gate_fc_us=%llu fc_sel_us=%llu sel_check_us=%llu "
		    "check_enq_us=%llu total_us=%llu cpu_us=%llu\n",
		    (unsigned)f->len, (unsigned)f->seen,
		    (unsigned long long)(gap / 1000u),
		    (unsigned long long)((f->t[LKPI_TXP_GATE] != 0 &&
		    f->t[LKPI_TXP_GATE] > f->t[LKPI_TXP_ENTRY]) ?
		    (f->t[LKPI_TXP_GATE] - f->t[LKPI_TXP_ENTRY]) / 1000u : 0),
		    (unsigned long long)((f->t[LKPI_TXP_FC] != 0 &&
		    f->t[LKPI_TXP_FC] > f->t[LKPI_TXP_GATE]) ?
		    (f->t[LKPI_TXP_FC] - f->t[LKPI_TXP_GATE]) / 1000u : 0),
		    (unsigned long long)((f->t[LKPI_TXP_SEL] != 0 &&
		    f->t[LKPI_TXP_SEL] > f->t[LKPI_TXP_FC]) ?
		    (f->t[LKPI_TXP_SEL] - f->t[LKPI_TXP_FC]) / 1000u : 0),
		    (unsigned long long)((f->t[LKPI_TXP_CHECK] != 0 &&
		    f->t[LKPI_TXP_CHECK] > f->t[LKPI_TXP_SEL]) ?
		    (f->t[LKPI_TXP_CHECK] - f->t[LKPI_TXP_SEL]) / 1000u : 0),
		    (unsigned long long)((f->t[LKPI_TXP_ENQ] != 0 &&
		    f->t[LKPI_TXP_ENQ] > f->t[LKPI_TXP_CHECK]) ?
		    (f->t[LKPI_TXP_ENQ] - f->t[LKPI_TXP_CHECK]) / 1000u : 0),
		    (unsigned long long)((f->t[LKPI_TXP_ENQ] != 0 &&
		    f->t[LKPI_TXP_ENQ] > f->t[LKPI_TXP_ENTRY]) ?
		    (f->t[LKPI_TXP_ENQ] - f->t[LKPI_TXP_ENTRY]) / 1000u : 0),
		    (unsigned long long)(cpu / 1000u));
		for (slot = LKPI_TXP_ENTRY + 1; slot < LKPI_TXP_NSLOT; slot++) {
			u64 d;

			if (f->t[slot] == 0 || f->t[slot - 1] == 0 ||
			    f->t[slot] <= f->t[slot - 1])
				continue;
			d = f->t[slot] - f->t[slot - 1];
			if (d > max[slot])
				max[slot] = d;
		}
		if (f->t[LKPI_TXP_ENQ] != 0 &&
		    f->t[LKPI_TXP_ENQ] - f->t[LKPI_TXP_ENTRY] > max[LKPI_TXP_ENTRY])
			max[LKPI_TXP_ENTRY] = f->t[LKPI_TXP_ENQ] -
			    f->t[LKPI_TXP_ENTRY];
	}
	lkpi_printf(ULOG_INFO_LEVEL, "txprobe: frames=%llu slots=%u "
	    "max_total_us=%llu max_gate_us=%llu max_fc_us=%llu "
	    "max_sel_us=%llu max_check_us=%llu max_enq_us=%llu\n",
	    (unsigned long long)lkpi_tx_probe_frames, lkpi_tx_probe_slots,
	    (unsigned long long)(max[LKPI_TXP_ENTRY] / 1000u),
	    (unsigned long long)(max[LKPI_TXP_GATE] / 1000u),
	    (unsigned long long)(max[LKPI_TXP_FC] / 1000u),
	    (unsigned long long)(max[LKPI_TXP_SEL] / 1000u),
	    (unsigned long long)(max[LKPI_TXP_CHECK] / 1000u),
	    (unsigned long long)(max[LKPI_TXP_ENQ] / 1000u));
	/* one dump describes one window; the next one samples from its start */
	memset(lkpi_tx_probe, 0, sizeof(lkpi_tx_probe));
	lkpi_tx_probe_next = 0;
	lkpi_tx_probe_arm = lkpi_tx_probe_slots;
	lkpi_tx_probe_skip = 0;
	lkpi_tx_probe_seen = 0;
	lkpi_tx_probe_frames = 0;
	lkpi_tx_probe_prev_entry = 0;
}

/*
 * Is this frame a data frame?  The queue selection below asks the frame's
 * type, and the interface's own predicate (ieee80211_is_data_present) is not
 * that question: it also requires the Protected bit to be clear.  Every frame
 * arriving at this port has already been through the platform's software
 * crypto - the tunnel carries finished MPDUs - so a CCMP data frame has
 * IEEE80211_FC1_PROTECTED set and that predicate answers false.  In mac80211
 * the crypto runs *after* the queue selection, so the predicate there never
 * sees the bit; here the type alone is what decides.
 */
static inline bool
lkpi80211_is_data_frame(__le16 fc)
{

	return (fc & cpu_to_le16(IEEE80211_FCTL_FTYPE)) ==
	    cpu_to_le16(IEEE80211_FTYPE_DATA);
}

void
lkpi80211_tx(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
    struct ieee80211_sta *sta, struct sk_buff *skb)
{
	LKPI_OP_TICK(TXQ);
	struct lkpi80211_hw_ctx *ctx;
	struct ieee80211_hdr *hdr;
	struct ieee80211_txq *txq = NULL;
	struct lkpi_tx_probe_frame *probe;
	__le16 fc;

	if (hw == NULL || skb == NULL)
		return;
	ctx = LKPI80211_CTX(hw);
	lkpi_tx_ctx = ctx;
	lkpi_txlat_mark_present(skb, LKPI_TXLAT_TXENTER);
	probe = lkpi80211_tx_probe_frame(skb->len);
	/*
	 * Every frame that reaches this entry is about to be handed to the
	 * driver's transmit op, which pushes its own descriptor on and declares
	 * that much room as hw->extra_tx_headroom.  A frame built outside the
	 * seam (a helper or the driver's own firmware page) may carry less, and
	 * the rtw88 USB path does not look at the push's answer: it writes the
	 * descriptor to the address the refusal returned (usb.c:590) and the
	 * zeroing lands wherever that is.  The board paid for it on 2026-11-04
	 * (a heap assertion right after the refusal).  Guard the boundary here
	 * and name the frame once: the seam is the only builder that reserves
	 * this room, so a frame that arrives short is a frame built elsewhere.
	 */
	if (skb_headroom(skb) < hw->extra_tx_headroom ||
	    (hw->extra_tx_headroom == 0 && skb_headroom(skb) < 48)) {
		static unsigned long short_frames;
		static bool said;

		short_frames++;
		if (!said) {
			said = true;
			hdr = (struct ieee80211_hdr *)skb->data;
			lkpi_printf(ULOG_ERROR_LEVEL,
			    "lkpi80211: tx frame fc=0x%04x len=%u has %u bytes of headroom, the driver declared %u - dropped\n",
			    le16_to_cpu(hdr->frame_control), skb->len,
			    skb_headroom(skb), hw->extra_tx_headroom);
		}
		lkpi_skb_free(skb);
		return;
	}
	hdr = (struct ieee80211_hdr *)skb->data;
	fc = hdr->frame_control;
	lkpi80211_tx_probe_stamp(probe, LKPI_TXP_GATE);
	lkpi80211_tx_probe_stamp(probe, LKPI_TXP_FC);

	/*
	 * The managed-exchange preparation, before the frame is handed down:
	 * Linux's MLME calls drv_mgd_prepare_tx right before the authentication
	 * (mlme.c:8991-8992) and association (mlme.c:2777) frames leave, and the
	 * AC 7260's driver turns that into session protection - a firmware time
	 * event that keeps the device on-channel and awake for the exchange
	 * (mvm/mac80211.c:4140-4152 -> iwl_mvm_protect_assoc).  Without it the
	 * board showed the authentication frame read out of the management queue
	 * by the device and then held until the queue was torn down - reclaimed
	 * with FIFO_FLUSHED, never transmitted, and the join's management timer
	 * expired instead.  The info record carries what Linux fills in: the
	 * subtype of the frame about to leave, link 0, zero duration, and
	 * was_assoc from the interface's own association state (the driver skips
	 * protection for a re-association of an already-associated interface).
	 */
#if LKPI_MGD_PREP
	if (vif != NULL && vif->type == NL80211_IFTYPE_STATION &&
	    ctx->ops->mgd_prepare_tx != NULL) {
		__le16 stype = (__le16)(fc & cpu_to_le16(IEEE80211_FCTL_STYPE));

		if (stype == cpu_to_le16(IEEE80211_STYPE_AUTH) ||
		    stype == cpu_to_le16(IEEE80211_STYPE_ASSOC_REQ) ||
		    stype == cpu_to_le16(IEEE80211_STYPE_REASSOC_REQ)) {
			struct ieee80211_prep_tx_info info;

			memset(&info, 0, sizeof(info));
			info.subtype = stype;
			info.link_id = 0;
			info.was_assoc = vif->cfg.assoc ? 1 : 0;
			ctx->ops->mgd_prepare_tx(hw, vif, &info);
		}
	}
#endif

	if (vif != NULL &&
	    !(IEEE80211_SKB_CB(skb)->flags & IEEE80211_TX_CTL_HW_80211_ENCAP) &&
	    !lkpi80211_is_data_frame(fc)) {
		/*
		 * The management/control branches of ieee80211_get_txq
		 * (tx.c:1319-1341): a frame that is not a data frame rides the
		 * station's management queue when a station owns it (a bufferable
		 * MMPDU, an association frame, or any frame on a station vif), and
		 * a bufferable frame no station owns rides the interface's own
		 * management queue.  The interface's `sta->uploaded` gate is a
		 * construction fact here: every station this port hands out was
		 * inserted and uploaded by lkpi80211_drv_sta_add above, so a
		 * station that is not NULL is an uploaded one.
		 */
		if ((!ieee80211_is_mgmt(fc) ||
		     ieee80211_is_bufferable_mmpdu(skb) ||
		     ieee80211_is_assoc(fc) ||
		     vif->type == NL80211_IFTYPE_STATION) &&
		    sta != NULL)
			txq = sta->txq[IEEE80211_NUM_TIDS];
		else if ((!ieee80211_is_mgmt(fc) ||
			  ieee80211_is_bufferable_mmpdu(skb)) && sta == NULL)
			txq = vif->txq_mgmt;
	} else if (sta != NULL) {
		/*
		 * The data branch (tx.c:1341-1348): a data frame owned by a
		 * station rides that station's per-TID queue, the TID read off
		 * the socket priority exactly as the interface selects it.  The
		 * AC 7260's driver enforces this from the other side: its
		 * transmit path for a station looks the frame's TID up in the
		 * station's queue table and refuses the frame when the queue was
		 * never allocated ("Invalid TXQ id", mvm/tx.c:1157) - which is
		 * what happened to the supplicant's EAPOL-Key 2/4 on the board
		 * while data frames still rode the legacy route.
		 */
		u8 tid = (u8)(skb->priority & IEEE80211_QOS_CTL_TID_MASK);

		if (tid < IEEE80211_NUM_TIDS)
			txq = sta->txq[tid];
	} else if (vif != NULL) {
		/* tx.c:1349-1350: no station, a data frame - the interface's
		 * own queue */
		txq = vif->txq;
	}

	lkpi80211_tx_probe_stamp(probe, LKPI_TXP_SEL);
	if (txq == NULL) {
		/* nothing owns it: the interface's own transmit entry */
		lkpi80211_drv_tx(hw, vif, sta, skb);
		return;
	}
	if (ctx->ops->wake_tx_queue == NULL) {
		/* a queue without a driver to wake would hold the frame forever;
		 * the interface's own entry is the honest fallback */
		lkpi80211_drv_tx(hw, vif, sta, skb);
		return;
	}
	lkpi80211_tx_headroom_check(hw, skb);
	lkpi80211_tx_probe_stamp(probe, LKPI_TXP_CHECK);
	/*
	 * The access category the queue belongs to, written where mac80211's
	 * ieee80211_select_queue() writes it.  The driver reads this field
	 * (rtw_txq_check_agg(), tx.c:576) and skips the VO value because a VO
	 * queue must not start block-ack; a freshly allocated skb carries 0,
	 * which is IEEE80211_AC_VO, so the driver saw every frame as
	 * voice-class and never armed a session.  The queue's AC was computed
	 * when it was allocated (lkpi_txq_alloc(), by TID); it only has to be
	 * copied onto the frame here.
	 */
	skb->queue_mapping = txq->ac;
	/*
	 * The queue is where a short-headroom frame gets its first chance to be
	 * named: once enqueued it belongs to the txq, and the dequeue guard can
	 * only see that it was too short after the driver's push already ate the
	 * headroom.  Count and name the first few here, at the only entry the
	 * port's own framing goes through.
	 */
	if (skb_headroom(skb) < hw->extra_tx_headroom) {
		static unsigned long queued_short;
		static bool said;

		queued_short++;
		if (!said) {
			said = true;
			lkpi_printf(ULOG_ERROR_LEVEL,
			    "lkpi80211: queued tx frame fc=0x%04x len=%u with %u bytes of headroom (need %u)\n",
			    (unsigned int)((struct ieee80211_hdr *)skb->data)->frame_control,
			    skb->len, skb_headroom(skb), hw->extra_tx_headroom);
		}
	}
	lkpi80211_tx_probe_stamp(probe, LKPI_TXP_ENQ);
	if (probe != NULL) {
		probe->seen = 1;
		probe->cpu1 = lkpi_txlat_cpu_ns();
	}
	lkpi_txlat_mark_present(skb, LKPI_TXLAT_ENQ);
	{
		u64 t0 = lkpi_txlat_now_ns();
		if (lkpi_txq_enqueue(txq, skb) != 0) {
			lkpi_skb_free(skb);
			return;
		}
		{
			u64 t1 = lkpi_txlat_now_ns();
			ieee80211_schedule_txq(hw, txq);
			{
				u64 t2 = lkpi_txlat_now_ns();
				u64 d;
				ctx->ops->wake_tx_queue(hw, txq);
				d = lkpi_txlat_now_ns() - t2;
				lkpi_tx_dbg_n++;
				lkpi_tx_dbg_wake_sum += d;
				if (d > lkpi_tx_dbg_wake_max)
					lkpi_tx_dbg_wake_max = d;
				d = t2 - t1;
				lkpi_tx_dbg_sched_sum += d;
				if (d > lkpi_tx_dbg_sched_max)
					lkpi_tx_dbg_sched_max = d;
				d = t1 - t0;
				lkpi_tx_dbg_enq_sum += d;
				if (d > lkpi_tx_dbg_enq_max)
					lkpi_tx_dbg_enq_max = d;
			}
		}
	}
	/*
	 * schedule_and_wake_txq (tx.c:1650-1661) ran above with the diagnostic
	 * spans around it: the queue joins its access category's list, then the
	 * driver is told to come and drain it.
	 */
}

/*
 * The platform's beacon template.  Called by the bridge when the MLME built
 * or updated the frame it transmits (a net80211 AP); the driver's
 * reserved-page / offload path reads it back through
 * ieee80211_beacon_get_tim(), exactly as a mac80211 driver reads what
 * mac80211 built.  A copy is kept: the caller's buffer is the tunnel's.
 */
void
lkpi80211_beacon_set(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
    const void *frame, size_t len, u16 tim_offset)
{
	struct lkpi80211_hw_ctx *ctx;
	u8 *copy;

	if (hw == NULL || frame == NULL || len < 24 || len > 4096)
		return;
	ctx = LKPI80211_CTX(hw);
	copy = kmalloc(len, GFP_KERNEL);
	if (copy == NULL)
		return;
	memcpy(copy, frame, len);
	kfree(ctx->beacon_tpl);
	ctx->beacon_tpl = copy;
	ctx->beacon_tpl_len = len;
	ctx->beacon_tim_off = tim_offset;
	ctx->beacon_sets++;
	(void)vif;
}

/*
 * The beacon family.  The template is whatever the platform's MLME built;
 * before the first one arrives (an access point that has not reached RUN) the
 * honest answer is NULL, said once so the log names the ordering instead of
 * leaving a silent gap in the reserved page.
 */
struct sk_buff *
ieee80211_beacon_get_tim(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
    u16 *tim_offset, u16 *tim_length, unsigned int link_id)
{
	struct lkpi80211_hw_ctx *ctx;
	struct sk_buff *skb;

	if (hw == NULL)
		return NULL;
	ctx = LKPI80211_CTX(hw);
	if (ctx->beacon_tpl == NULL) {
		static int said;

		if (!said) {
			said = 1;
			lkpi_printf(ULOG_INFO_LEVEL,
			    "lkpi80211: beacon requested before the platform supplied a template\n");
		}
		return NULL;
	}
	skb = alloc_skb((unsigned int)ctx->beacon_tpl_len +
	    hw->extra_tx_headroom, GFP_KERNEL);
	if (skb == NULL)
		return NULL;
	skb_reserve(skb, hw->extra_tx_headroom);
	skb_put(skb, (unsigned int)ctx->beacon_tpl_len);
	memcpy(skb->data, ctx->beacon_tpl, ctx->beacon_tpl_len);
	if (tim_offset != NULL)
		*tim_offset = ctx->beacon_tim_off;
	if (tim_length != NULL)
		*tim_length = 0;
	(void)vif;
	(void)link_id;
	return skb;
}

/*
 * The driver's station-state hook, whichever shape it declares.  A driver with
 * .sta_state is given every transition; one without it is given .sta_add at
 * AUTH -> ASSOC and .sta_remove at ASSOC -> AUTH, and the NOTEXIST boundaries
 * reach no driver code at all - exactly what the interface's own dispatcher
 * does for that case (net/mac80211/driver-ops.c:drv_sta_state).
 */
static int
sta_state_call(struct lkpi80211_hw_ctx *ctx, struct ieee80211_hw *hw,
    struct ieee80211_vif *vif, struct ieee80211_sta *sta,
    enum ieee80211_sta_state old_state, enum ieee80211_sta_state new_state)
{

	if (ctx->ops->sta_state != NULL)
		return ctx->ops->sta_state(hw, vif, sta, old_state, new_state);
	if (old_state == IEEE80211_STA_AUTH &&
	    new_state == IEEE80211_STA_ASSOC) {
		if (ctx->ops->sta_add != NULL)
			return ctx->ops->sta_add(hw, vif, sta);
	} else if (old_state == IEEE80211_STA_ASSOC &&
	    new_state == IEEE80211_STA_AUTH) {
		if (ctx->ops->sta_remove != NULL)
			ctx->ops->sta_remove(hw, vif, sta);
	}
	return 0;
}

struct ieee80211_sta *
lkpi80211_drv_sta_add(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
    const u8 addr[6], u16 aid)
{
	LKPI_OP_TICK(STA_ADD);
	struct lkpi80211_hw_ctx *ctx;
	struct ieee80211_sta *sta;
	unsigned int i;
	unsigned int slot;
	int ret;

	if (hw == NULL || addr == NULL)
		return NULL;
	ctx = LKPI80211_CTX(hw);
	if (ieee80211_find_sta_by_ifaddr(hw, addr, NULL) != NULL)
		return ieee80211_find_sta_by_ifaddr(hw, addr, NULL);
	for (slot = 0; slot < CONFIG_LKPI80211_MAX_STAS; slot++)
		if (ctx->stas[slot] == NULL)
			break;
	if (slot == CONFIG_LKPI80211_MAX_STAS) {
		lkpi_printf(ULOG_ERROR_LEVEL, "lkpi80211: sta table full\n");
		return NULL;
	}
	sta = kzalloc(offsetof(struct ieee80211_sta, drv_priv) +
	    (size_t)hw->sta_data_size, GFP_KERNEL);
	if (sta == NULL)
		return NULL;
	memcpy(sta->addr, addr, 6);
	memcpy(sta->deflink.addr, addr, 6);
	sta->aid = aid;
	ctx->stas[slot] = sta;
	/*
	 * The station's default link, wired the way the interface wires every
	 * station, MLD or not (net/mac80211/sta_info.c:sta_info_add_link does
	 * `rcu_assign_pointer(sta->link[link_id], link_info)` and, for a
	 * non-MLD, links the deflink at id 0).  A driver that needs the peer's
	 * link record dereferences sta->link[link_id] and gives up when it is
	 * NULL: rtw89's association handler reads it to fill the CMAC table
	 * ("cannot find exact link_sta for link_id 0", measured on the board
	 * 2026-10-10 - the chip then ran the association without its CMAC
	 * entry, so every data frame it sent went unanswered).
	 */
	sta->deflink.sta = sta;
	sta->deflink.link_id = 0;
	sta->link[0] = &sta->deflink;
	/*
	 * The station's spatial-stream count, never below one: upstream's
	 * ieee80211_sta_init_nss_bw_capa ends with `max_t(u8, 1, rx_nss)`
	 * (net/mac80211/sta_info.c:3600), and every driver reads the number as
	 * "at least a single stream is available".  Left zero, a driver that
	 * feeds it into an N-1 encoding underflows: rtw89's rate-adaptation
	 * setup computes min(link_sta->rx_nss, hal.tx_nss) - 1 (phy.c:482)
	 * and stores it in a 3-bit field, so zero becomes 7 (core.h:4515) -
	 * a spatial-stream count no 1T1R chip can honor, in the RA table the
	 * firmware uses to pick data rates.  Management frames keep their
	 * forced basic rates and flow; data frames (the 4-way handshake's
	 * message 2, DHCP) go out with a rate configuration the firmware can
	 * not realize, which matches the board's split exactly (messages 1 of
	 * 4 received, our message 2 sent through USB without an accepted
	 * answer).
	 */
	sta->deflink.rx_nss = 1;
	/*
	 * The station's per-TID txqs, before the driver hears about the station:
	 * its station setup walks them to initialize the driver-private queue
	 * state (rtw89 mac80211.c:516-517).
	 */
	for (i = 0; i < IEEE80211_NUM_TIDS; i++)
		sta->txq[i] = lkpi_txq_alloc(hw, vif, sta, (u8)i);
	/*
	 * The station's management-MPDU queue, for the drivers that declared it:
	 * the interface creates sta->txq[IEEE80211_NUM_TIDS] exactly when the
	 * driver opted in through its hw flags - STA_MMPDU_TXQ on a station vif,
	 * BUFF_MMPDU_TXQ otherwise (net/mac80211/tx.c:1545-1556) - and the
	 * transmit path routes the station's management frames through it.  The
	 * declared flag is consumed here; a driver that did not declare it keeps
	 * the index NULL and its management frames reach .tx instead (the branch
	 * a walk of the per-TID queues answers by skipping the NULL entry).
	 */
	if (ieee80211_hw_check(hw, STA_MMPDU_TXQ))
		sta->txq[IEEE80211_NUM_TIDS] =
		    lkpi_txq_alloc(hw, vif, sta, IEEE80211_NUM_TIDS);
	/*
	 * The station appears: the upload step of the ladder, the one mac80211
	 * runs while it prepares a connection - ieee80211_prep_connection
	 * inserts and uploads the AP's station before the authentication
	 * request leaves, which is what lets the transmit path find the peer
	 * and its queues.  NONE -> AUTH is skipped: no driver in this
	 * repository acts on it.  The association's own transition
	 * (AUTH -> ASSOC) is lkpi80211_drv_sta_assoc below.
	 */
	ret = sta_state_call(ctx, hw, vif, sta, IEEE80211_STA_NOTEXIST,
	    IEEE80211_STA_NONE);
	if (ret != 0) {
		lkpi_printf(ULOG_ERROR_LEVEL, "lkpi80211: sta add refused (%d)\n", ret);
		ctx->stas[slot] = NULL;
		lkpi_txq_free_sta(sta);
		kfree(sta);
		return NULL;
	}
	return sta;
}

/*
 * Fill the station's negotiated capabilities before it associates.  mac80211
 * derives these from the association response and puts them in the station
 * record before AUTH -> ASSOC; the driver's firmware rate-adaptation table is
 * built from that record at the ASSOC step.  A record left at zero (the shape
 * a station created without this seam has) makes rtw88 compute an empty
 * ra_mask, and every data frame then goes out at the basic rate.
 */
int
lkpi80211_drv_sta_caps(struct ieee80211_hw *hw, struct ieee80211_sta *sta,
    const struct lkpi80211_sta_caps *caps)
{
	LKPI_OP_TICK(STA_CAPS);
	struct ieee80211_link_sta *link;

	if (hw == NULL || sta == NULL || caps == NULL)
		return (-EINVAL);
	link = &sta->deflink;
	/*
	 * The seam's bitmap is in 2.4 GHz band order (bit 0 = 1 Mbit/s through
	 * bit 11 = 54 Mbit/s), which is also the 2.4 GHz band's index space.
	 * The 5 GHz band's bitrates start at 6 Mbit/s, so its index space is
	 * the OFDM tail shifted down by four; rtw88 shifts it back up when it
	 * builds the 5 GHz rate mask.  Filling only the 2.4 GHz slot leaves a
	 * 5 GHz association with an empty legacy rate mask.
	 */
	link->supp_rates[NL80211_BAND_2GHZ] = caps->supp_rates;
	link->supp_rates[NL80211_BAND_5GHZ] = caps->supp_rates >> 4;
	link->ht_cap.ht_supported = (caps->ht_cap != 0 && caps->ht_mcs != 0);
	link->ht_cap.cap = caps->ht_cap;
	link->ht_cap.ampdu_factor = caps->ampdu_factor & 0x3;
	link->ht_cap.ampdu_density = caps->ampdu_density & 0x7;
	link->ht_cap.mcs.rx_mask[0] = (u8)(caps->ht_mcs & 0xff);
	link->rx_nss = caps->rx_nss != 0 ? caps->rx_nss : 1;
	return (0);
}

/*
 * The association step of the station ladder (AUTH -> ASSOC), driven where the
 * association actually completes - the seam's joined notification.  Split from
 * the upload step above because the two happen at different moments: mac80211
 * uploads the peer before the authentication request and associates it only
 * when the association response arrives, and this port's seam has the same two
 * moments (the bridge's AUTH entry and its RUN entry).
 */
int
lkpi80211_drv_sta_assoc(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
    struct ieee80211_sta *sta, u16 aid)
{
	LKPI_OP_TICK(STA_ASSOC);
	struct lkpi80211_hw_ctx *ctx;

	if (hw == NULL || sta == NULL)
		return -EINVAL;
	ctx = LKPI80211_CTX(hw);
	sta->aid = aid;
	return sta_state_call(ctx, hw, vif, sta, IEEE80211_STA_AUTH,
	    IEEE80211_STA_ASSOC);
}

/*
 * The authorization step of the station ladder (ASSOC -> AUTHORIZED).
 * mac80211 runs it immediately after the association on an interface without a
 * control port (net/mac80211/mlme.c: the two move_state calls after the
 * association response), and it is a step drivers act on.  iwlwifi is the one
 * that matters here: at AUTHORIZED and above its transmit path sets
 * TX_CMD_FLG_STA_RATE and lets the firmware rate table choose (mvm/tx.c), it
 * initialises that table for the station's links, and it re-sends the MAC
 * context authorized; below AUTHORIZED the rate comes from
 * info->control.rates[0], which this port's seams fill with idx 0 (CCK
 * 1 Mbit/s on 2.4 GHz).
 *
 * Only the open-network shape is here: with a control port mac80211 defers
 * this step to the key install, and this port has no such notification yet.
 * A driver refusal is logged and reported, never fatal - a station that is
 * joined stays joined; the caller decides whether to unwind the flag.
 */
int
lkpi80211_drv_sta_authorized(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
    struct ieee80211_sta *sta)
{
	LKPI_OP_TICK(STA_AUTHORIZED);
	struct lkpi80211_hw_ctx *ctx;
	int ret;

	if (hw == NULL || sta == NULL)
		return -EINVAL;
	ctx = LKPI80211_CTX(hw);
	ret = sta_state_call(ctx, hw, vif, sta, IEEE80211_STA_ASSOC,
	    IEEE80211_STA_AUTHORIZED);
	if (ret != 0)
		lkpi_printf(ULOG_ERROR_LEVEL,
		    "lkpi80211: sta assoc->authorized refused (%d)\n", ret);
	return ret;
}

/*
 * The reverse step before a joined station is wound down.  mac80211 steps a
 * station from AUTHORIZED back to ASSOC before it destroys it
 * (net/mac80211/sta_info.c), and a driver's ASSOC -> AUTH handler assumes it
 * arrives from ASSOC.  Best effort: a driver that never accepted the
 * authorization has nothing to step down from, and the caller only calls this
 * when it recorded that the step was taken.
 */
int
lkpi80211_drv_sta_deauthorized(struct ieee80211_hw *hw,
    struct ieee80211_vif *vif, struct ieee80211_sta *sta)
{
	LKPI_OP_TICK(STA_DEAUTHORIZED);
	struct lkpi80211_hw_ctx *ctx;

	if (hw == NULL || sta == NULL)
		return -EINVAL;
	ctx = LKPI80211_CTX(hw);
	return sta_state_call(ctx, hw, vif, sta, IEEE80211_STA_AUTHORIZED,
	    IEEE80211_STA_ASSOC);
}

/* the slot release both wind-downs share: the station's table entry, its
 * queues, then the record itself */
static void
sta_release(struct lkpi80211_hw_ctx *ctx, struct ieee80211_sta *sta)
{
	unsigned int i;

	for (i = 0; i < CONFIG_LKPI80211_MAX_STAS; i++)
		if (ctx->stas[i] == sta) {
			ctx->stas[i] = NULL;
			/* after the driver's teardown: it still reads the queues
			 * its station setup initialized */
			lkpi_txq_free_sta(sta);
			kfree(sta);
			return;
		}
}

void
lkpi80211_drv_sta_remove(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
    struct ieee80211_sta *sta)
{
	LKPI_OP_TICK(STA_REMOVE);
	struct lkpi80211_hw_ctx *ctx;

	if (hw == NULL || sta == NULL)
		return;
	ctx = LKPI80211_CTX(hw);
	/* the ladder back down, in the order the interface runs it: the
	 * association ends, then the station is gone */
	(void)sta_state_call(ctx, hw, vif, sta, IEEE80211_STA_ASSOC,
	    IEEE80211_STA_AUTH);
	(void)sta_state_call(ctx, hw, vif, sta, IEEE80211_STA_NONE,
	    IEEE80211_STA_NOTEXIST);
	sta_release(ctx, sta);
}

/*
 * The wind-down of a station that never associated: mac80211 destroys the AP's
 * station when a connection attempt ends before the association (a failed
 * authentication), and the driver's view has to follow - the station's ladder
 * is stepped from where it actually stands (NONE -> NOTEXIST), not through an
 * association that never happened.
 */
void
lkpi80211_drv_sta_free(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
    struct ieee80211_sta *sta)
{
	LKPI_OP_TICK(STA_FREE);
	struct lkpi80211_hw_ctx *ctx;

	if (hw == NULL || sta == NULL)
		return;
	ctx = LKPI80211_CTX(hw);
	(void)sta_state_call(ctx, hw, vif, sta, IEEE80211_STA_NONE,
	    IEEE80211_STA_NOTEXIST);
	sta_release(ctx, sta);
}

/*
 * [LNX] net/mac80211/util.c:ieee80211_vif_to_wdev returns `&vif_to_sdata(vif)->wdev`
 * - the wireless_dev the interface embeds in each sub-interface.  This port has
 * no sub_if_data; the vif's slot in the hw context carries the embedded wdev
 * (ctx->wdevs[i], filled at vif add), so the same address the driver would read
 * maps back here.  A compiled caller reads only iftype (the firmware
 * debug-trigger match, mvm/time-event.c:274) and wiphy.
 */
struct wireless_dev *
ieee80211_vif_to_wdev(struct ieee80211_vif *vif)
{
	struct lkpi80211_hw_ctx *ctx;
	struct ieee80211_hw *hw;
	unsigned int i;

	if (vif == NULL)
		return NULL;
	hw = vif_hw(vif);
	if (hw == NULL)
		return NULL;
	ctx = LKPI80211_CTX(hw);
	for (i = 0; i < CONFIG_LKPI80211_MAX_VIFS; i++)
		if (ctx->vifs[i] == vif)
			return &ctx->wdevs[i];
	return NULL;
}

struct ieee80211_hw *
wiphy_to_ieee80211_hw(struct wiphy *wiphy)
{
	struct lkpi80211_hw_ctx *ctx;
	/*
	 * [LNX] include/net/mac80211.h: the interface answers this with
	 * container_of over its own local record, and the same holds here for
	 * the same reason: this port embeds the wiphy in the hw context it
	 * allocates (hw first, wiphy behind it), so the address a driver read
	 * out of hw->wiphy maps back to the hw it came from.
	 */
	if (wiphy == NULL)
		return NULL;
	ctx = container_of(wiphy, struct lkpi80211_hw_ctx, wiphy);
	return &ctx->hw;
}

void
wiphy_rfkill_set_hw_state(struct wiphy *wiphy, bool blocked)
{

	/*
	 * [LNX] net/wireless/rfkill.c: report the hardware RF-kill switch.  The
	 * consumer is the rfkill subsystem, which this port does not carry (the
	 * stack on the other side of the bridge is net80211, and nothing there
	 * listens for it), so the notice has no destination and is dropped
	 * rather than invented.
	 */
	(void)wiphy;
	(void)blocked;
}

void
wiphy_rfkill_start_polling(struct wiphy *wiphy)
{

	/* [LNX] net/wireless/rfkill.c: the polling variant of the same notice */
	(void)wiphy;
}

void
wiphy_rfkill_stop_polling(struct wiphy *wiphy)
{

	(void)wiphy;
}

struct ieee80211_vif *
lkpi80211_hw_vif(struct ieee80211_hw *hw, unsigned int idx)
{

	if (hw == NULL || idx >= CONFIG_LKPI80211_MAX_VIFS)
		return NULL;
	return LKPI80211_CTX(hw)->vifs[idx];
}

struct ieee80211_sta *
lkpi80211_hw_sta(struct ieee80211_hw *hw, unsigned int idx)
{

	if (hw == NULL || idx >= CONFIG_LKPI80211_MAX_STAS)
		return NULL;
	return LKPI80211_CTX(hw)->stas[idx];
}

/*
 * The walk the interface's for_each_station() macro is written against: the
 * next occupied station slot after `prev`, or the first one when `prev` is
 * NULL.  A slot index is the cursor, so a station removed mid-walk ends the
 * walk rather than skipping its neighbour - the same "the table moved under
 * you" the interface's own iterator answers by restarting from the caller.
 */
struct ieee80211_sta *
lkpi80211_hw_sta_next(struct ieee80211_hw *hw, struct ieee80211_sta *prev)
{
	struct lkpi80211_hw_ctx *ctx;
	unsigned int i = 0;

	if (hw == NULL)
		return NULL;
	ctx = LKPI80211_CTX(hw);
	if (prev != NULL) {
		for (i = 0; i < CONFIG_LKPI80211_MAX_STAS; i++)
			if (ctx->stas[i] == prev)
				break;
		if (i == CONFIG_LKPI80211_MAX_STAS)
			return NULL;	/* a station this hw does not hold */
		i++;
	}
	for (; i < CONFIG_LKPI80211_MAX_STAS; i++)
		if (ctx->stas[i] != NULL)
			return ctx->stas[i];
	return NULL;
}

unsigned int
lkpi80211_hw_vif_count(struct ieee80211_hw *hw)
{
	unsigned int i, n = 0;

	if (hw == NULL)
		return 0;
	for (i = 0; i < CONFIG_LKPI80211_MAX_VIFS; i++)
		if (LKPI80211_CTX(hw)->vifs[i] != NULL)
			n++;
	return n;
}

void *
lkpi80211_hw_priv(struct ieee80211_hw *hw)
{

	return hw != NULL ? hw->priv : NULL;
}
