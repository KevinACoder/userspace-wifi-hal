/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * @file    lkpi_txlat.c
 * @brief   The transmit timeline recorder: stamps, log2 histograms, a print.
 *
 * See lkpi_txlat.h for the five boundaries and the record's placement.  The
 * clock is the monotonic host clock on the POSIX/FreeBSD builds and the kernel
 * tick (milliseconds) everywhere else, so the module stays portable.
 *
 * Everything is off unless lkpi_txlat_enable(1) runs (the daemon reads
 * UWIFI_TX_LAT); with it off the marks are a branch on a static int.
 */

#include <stdio.h>
#include <string.h>

#if defined(__linux__) || defined(__FreeBSD__) || defined(__OpenBSD__)
#include <time.h>
#endif

#include "lkpi_txlat.h"

#define	LKPI_TXLAT_BUCKETS	28

struct lkpi_txlat_histo {
	u32	count;
	u32	overflow;
	u64	total_ns;
	u64	max_ns;
	u32	bucket[LKPI_TXLAT_BUCKETS];
};

enum lkpi_txlat_hist {
	H_REQ_TXENTER = 0,
	H_TXENTER_ENQ,
	H_ENQ_PUSH,
	H_REQ_PUSH,
	H_PUSH_SUBMIT,
	H_SUBMIT_URB,
	H_URB_REPORT,
	H_REQ_DONE,
	H_TOTAL
};

static const char *const lkpi_txlat_names[H_TOTAL] = {
	"req_txenter",
	"txenter_enq",
	"enq_push",
	"req_push",
	"push_submit",
	"submit_urb",
	"urb_report",
	"req_done",
};

static struct lkpi_txlat_histo lkpi_txlat_h[H_TOTAL];

static struct {
	u32	frames;
	u32	agg[4];
	u32	report_lost;
	u32	nostamp;
} lkpi_txlat_c;

static int lkpi_txlat_on;

u64
lkpi_txlat_now_ns(void)
{
#if defined(__linux__) || defined(__FreeBSD__) || defined(__OpenBSD__)
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((u64)ts.tv_sec * 1000000000ULL + (u64)ts.tv_nsec);
#else
	return ((u64)lkpi_ktime_get());
#endif
}

u64
lkpi_txlat_cpu_ns(void)
{
#if defined(__linux__) || defined(__FreeBSD__) || defined(__OpenBSD__)
	struct timespec ts;

	if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0)
		return (0);
	return ((u64)ts.tv_sec * 1000000000ULL + (u64)ts.tv_nsec);
#else
	return (0);
#endif
}

static struct lkpi_txlat_slot *
lkpi_txlat_of(struct sk_buff *skb, int alloc)
{
	struct lkpi_txlat_slot *slot;

	if (skb == NULL)
		return (NULL);
	slot = (struct lkpi_txlat_slot *)(void *)
	    ((char *)skb->cb + LKPI_TXLAT_SLOT_OFFSET);
	if (!alloc && slot->magic != LKPI_TXLAT_MAGIC)
		return (NULL);
	if (alloc && slot->magic != LKPI_TXLAT_MAGIC) {
		memset(slot, 0, sizeof(*slot));
		slot->magic = LKPI_TXLAT_MAGIC;
	}
	return (slot);
}

static void
lkpi_txlat_add(enum lkpi_txlat_hist h, u64 delta_ns)
{
	struct lkpi_txlat_histo *histo = &lkpi_txlat_h[h];
	unsigned int idx = 0;
	u64 v = delta_ns;

	while (v > 1u && idx < LKPI_TXLAT_BUCKETS - 1u) {
		v >>= 1;
		idx++;
	}
	histo->count++;
	histo->total_ns += delta_ns;
	histo->bucket[idx]++;
	if (delta_ns > histo->max_ns)
		histo->max_ns = delta_ns;
	if (idx == LKPI_TXLAT_BUCKETS - 1u && delta_ns > (1ULL << 27))
		histo->overflow++;
}

void
lkpi_txlat_enable(unsigned int on)
{

	lkpi_txlat_on = (on != 0);
}

int
lkpi_txlat_enabled(void)
{

	return (lkpi_txlat_on);
}

void
lkpi_txlat_mark(struct sk_buff *skb, enum lkpi_txlat_stage slot)
{
	struct lkpi_txlat_slot *rec;

	if (!lkpi_txlat_on || slot >= LKPI_TXLAT_NSLOT)
		return;
	rec = lkpi_txlat_of(skb, 1);
	if (rec != NULL)
		rec->t[slot] = lkpi_txlat_now_ns();
}

void
lkpi_txlat_mark_present(struct sk_buff *skb, enum lkpi_txlat_stage slot)
{
	struct lkpi_txlat_slot *rec;

	if (!lkpi_txlat_on || slot >= LKPI_TXLAT_NSLOT)
		return;
	rec = lkpi_txlat_of(skb, 0);
	if (rec != NULL)
		rec->t[slot] = lkpi_txlat_now_ns();
}

void
lkpi_txlat_urb_done(struct sk_buff *skb)
{
	struct lkpi_txlat_slot *rec;
	u64 now;

	if (!lkpi_txlat_on)
		return;
	rec = lkpi_txlat_of(skb, 0);
	if (rec == NULL)
		return;
	now = lkpi_txlat_now_ns();
	if (rec->t[LKPI_TXLAT_SUBMIT] != 0 && now > rec->t[LKPI_TXLAT_SUBMIT])
		lkpi_txlat_add(H_SUBMIT_URB, now - rec->t[LKPI_TXLAT_SUBMIT]);
	rec->t[LKPI_TXLAT_URB_DONE] = now;
}

void
lkpi_txlat_report(struct sk_buff *skb)
{
	struct lkpi_txlat_slot *rec;
	u64 now;

	if (!lkpi_txlat_on)
		return;
	rec = lkpi_txlat_of(skb, 0);
	if (rec == NULL)
		return;
	now = lkpi_txlat_now_ns();
	if (rec->t[LKPI_TXLAT_URB_DONE] != 0 &&
	    now > rec->t[LKPI_TXLAT_URB_DONE])
		lkpi_txlat_add(H_URB_REPORT, now - rec->t[LKPI_TXLAT_URB_DONE]);
}

void
lkpi_txlat_finish(struct sk_buff *skb)
{
	struct lkpi_txlat_slot *rec;
	u64 now;

	if (!lkpi_txlat_on)
		return;
	rec = lkpi_txlat_of(skb, 0);
	if (rec == NULL) {
		lkpi_txlat_c.nostamp++;
		return;
	}
	now = lkpi_txlat_now_ns();
	if (rec->t[LKPI_TXLAT_REQUEST] != 0 &&
	    rec->t[LKPI_TXLAT_TXENTER] != 0 &&
	    rec->t[LKPI_TXLAT_TXENTER] > rec->t[LKPI_TXLAT_REQUEST])
		lkpi_txlat_add(H_REQ_TXENTER,
		    rec->t[LKPI_TXLAT_TXENTER] - rec->t[LKPI_TXLAT_REQUEST]);
	if (rec->t[LKPI_TXLAT_TXENTER] != 0 &&
	    rec->t[LKPI_TXLAT_ENQ] != 0 &&
	    rec->t[LKPI_TXLAT_ENQ] > rec->t[LKPI_TXLAT_TXENTER])
		lkpi_txlat_add(H_TXENTER_ENQ,
		    rec->t[LKPI_TXLAT_ENQ] - rec->t[LKPI_TXLAT_TXENTER]);
	if (rec->t[LKPI_TXLAT_ENQ] != 0 &&
	    rec->t[LKPI_TXLAT_PUSH] != 0 &&
	    rec->t[LKPI_TXLAT_PUSH] > rec->t[LKPI_TXLAT_ENQ])
		lkpi_txlat_add(H_ENQ_PUSH,
		    rec->t[LKPI_TXLAT_PUSH] - rec->t[LKPI_TXLAT_ENQ]);
	now = lkpi_txlat_now_ns();	if (rec->t[LKPI_TXLAT_REQUEST] != 0 && now > rec->t[LKPI_TXLAT_REQUEST])
		lkpi_txlat_add(H_REQ_DONE, now - rec->t[LKPI_TXLAT_REQUEST]);
	if (rec->t[LKPI_TXLAT_REQUEST] != 0 &&
	    rec->t[LKPI_TXLAT_PUSH] != 0 &&
	    rec->t[LKPI_TXLAT_PUSH] > rec->t[LKPI_TXLAT_REQUEST])
		lkpi_txlat_add(H_REQ_PUSH,
		    rec->t[LKPI_TXLAT_PUSH] - rec->t[LKPI_TXLAT_REQUEST]);
	if (rec->t[LKPI_TXLAT_PUSH] != 0 && rec->t[LKPI_TXLAT_SUBMIT] != 0 &&
	    rec->t[LKPI_TXLAT_SUBMIT] > rec->t[LKPI_TXLAT_PUSH])
		lkpi_txlat_add(H_PUSH_SUBMIT,
		    rec->t[LKPI_TXLAT_SUBMIT] - rec->t[LKPI_TXLAT_PUSH]);
	lkpi_txlat_c.frames++;
	rec->magic = 0;
}

void
lkpi_txlat_note_agg(unsigned int frames)
{
	unsigned int idx;

	if (!lkpi_txlat_on)
		return;
	idx = frames >= 3u ? 3u : frames;
	lkpi_txlat_c.agg[idx < 4u ? idx : 3u]++;
}

void
lkpi_txlat_note_report_lost(unsigned int frames)
{

	if (!lkpi_txlat_on)
		return;
	lkpi_txlat_c.report_lost += frames;
}

static u64
lkpi_txlat_percentile(const struct lkpi_txlat_histo *histo, unsigned int pct)
{
	u64 want;
	u64 seen = 0;
	unsigned int i;

	if (histo->count == 0)
		return (0);
	want = ((u64)histo->count * pct + 99u) / 100u;
	for (i = 0; i < LKPI_TXLAT_BUCKETS; i++) {
		seen += histo->bucket[i];
		if (seen >= want)
			return (1ULL << i);
	}
	return (histo->max_ns);
}

void
lkpi_txlat_print(void)
{
	unsigned int i;

	for (i = 0; i < H_TOTAL; i++) {
		const struct lkpi_txlat_histo *histo = &lkpi_txlat_h[i];

		fprintf(stderr,
		    "txlat: %-12s n=%u p50_us=%llu p90_us=%llu max_us=%llu\n",
		    lkpi_txlat_names[i], histo->count,
		    (unsigned long long)(lkpi_txlat_percentile(histo, 50) /
		    1000u),
		    (unsigned long long)(lkpi_txlat_percentile(histo, 90) /
		    1000u),
		    (unsigned long long)(histo->max_ns / 1000u));
	}
	fprintf(stderr,
	    "txlat: counters frames=%u agg1=%u agg2=%u agg3p=%u "
	    "report_lost=%u nostamp=%u\n",
	    lkpi_txlat_c.frames, lkpi_txlat_c.agg[1], lkpi_txlat_c.agg[2],
	    lkpi_txlat_c.agg[3], lkpi_txlat_c.report_lost,
	    lkpi_txlat_c.nostamp);
}

void
lkpi_txlat_reset(void)
{

	memset(lkpi_txlat_h, 0, sizeof(lkpi_txlat_h));
	memset(&lkpi_txlat_c, 0, sizeof(lkpi_txlat_c));
}