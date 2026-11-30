/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * uwifi genl mock -- hardware-independent receiver for the if_uwifi bridge.
 *
 * The product path is
 *
 *   net80211 -> if_uwifi -> FreeBSD generic netlink -> userspace daemon
 *
 * and the daemon is the half that cannot be tested without the USB dongle.
 * This program replaces the daemon with a pure log-and-ack receiver: it joins
 * the "uwifi"/"events" group, acknowledges every TX event with TX_DONE, closes
 * a software scan when the kernel says the scan window ended, and injects a
 * fixed beacon on one channel so a station vap can reach the AUTH state.
 *
 * It is a test fixture, not product code: it never decides 802.11 protocol,
 * never touches the HAL, and is built only for the FreeBSD test image.  Two
 * variants are built from the same source: one with the current netlink client
 * and one with the pre-fix client (git revision ddf0e8e), so the receive path
 * can be compared A/B on the board without a radio.
 */
#include <sys/socket.h>
#include <sys/types.h>

#include <errno.h>
#include <getopt.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "uwifi_genl.h"
#include "uwifi_genl_client.h"

#ifdef UWIFI_GENL_TEST_LEGACY_RECV
/*
 * Pre-fix one-message-per-recv parser, linked only into the legacy variant.
 * The product client has no such branch; see legacy_recv.c.
 */
int uwifi_genl_recv_legacy(struct uwifi_genl *g, struct uwifi_genl_event *ev,
    int timeout_ms);
#endif

#define MOCK_VERSION	"1"

static volatile sig_atomic_t g_stop;
static volatile sig_atomic_t g_stats_requested;

static struct uwifi_genl *g_genl;

static uint8_t g_mock_mac[6] = { 0x02, 0x00, 0x00, 0x00, 0x01, 0x00 };
static uint8_t g_bssid[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
static uint8_t g_ssid[32] = "aclass-test";
static int g_ssid_len = 11;
static uint32_t g_beacon_freq = 2432;
static int g_beacon_ie_channel = 5;
static int g_delay_ms;
static int g_stall_ms;
static int g_stall_every;
static int g_stall_count;
static int g_since_stall;
static int g_duration_s;
static int g_verbose;

struct mock_stats {
	uint64_t	tx;
	uint64_t	auth;
	uint64_t	assoc;
	uint64_t	probe;
	uint64_t	data;
	uint64_t	other_mgmt;
	uint64_t	scan_start;
	uint64_t	scan_end;
	uint64_t	channel;
	uint64_t	vif_add;
	uint64_t	start;
	uint64_t	bss;
	uint64_t	sta_add;
	uint64_t	other_evt;
	uint64_t	txdone_err;
	uint64_t	recv_err;
	uint64_t	command_err;
};

static struct mock_stats g_stats;

static void
sleep_ms(unsigned int ms)
{
	struct timespec ts;

	if (ms == 0)
		return;
	ts.tv_sec = ms / 1000u;
	ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
	(void)nanosleep(&ts, NULL);
}

static void
on_stop(int sig)
{
	(void)sig;
	g_stop = 1;
}

static void
on_stats(int sig)
{
	(void)sig;
	g_stats_requested = 1;
}

static void
dump_stats(void)
{
	fprintf(stderr,
	    "mock-stats: tx=%llu auth=%llu assoc=%llu probe=%llu data=%llu "
	    "other_mgmt=%llu scan_start=%llu scan_end=%llu channel=%llu "
	    "vif_add=%llu start=%llu bss=%llu sta_add=%llu other=%llu "
	    "txdone_err=%llu recv_err=%llu command_err=%llu\n",
	    (unsigned long long)g_stats.tx,
	    (unsigned long long)g_stats.auth,
	    (unsigned long long)g_stats.assoc,
	    (unsigned long long)g_stats.probe,
	    (unsigned long long)g_stats.data,
	    (unsigned long long)g_stats.other_mgmt,
	    (unsigned long long)g_stats.scan_start,
	    (unsigned long long)g_stats.scan_end,
	    (unsigned long long)g_stats.channel,
	    (unsigned long long)g_stats.vif_add,
	    (unsigned long long)g_stats.start,
	    (unsigned long long)g_stats.bss,
	    (unsigned long long)g_stats.sta_add,
	    (unsigned long long)g_stats.other_evt,
	    (unsigned long long)g_stats.txdone_err,
	    (unsigned long long)g_stats.recv_err,
	    (unsigned long long)g_stats.command_err);
}

/*
 * Build a minimal open-network beacon.  The station only needs a BSS entry to
 * enter AUTH; the mock never answers the AUTH itself.
 */
static size_t
build_beacon(uint8_t *buf, size_t buflen, uint8_t channel)
{
	uint8_t *p = buf;
	int i;
	static const uint8_t rates[] = {
		0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24
	};

	if (buflen < 96)
		return (0);
	memset(buf, 0, buflen);
	p[0] = 0x80;		/* beacon */
	p[1] = 0x00;
	p[2] = 0x00;
	p[3] = 0x00;
	memset(p + 4, 0xff, 6);	/* DA */
	memcpy(p + 10, g_bssid, 6);	/* SA */
	memcpy(p + 16, g_bssid, 6);	/* BSSID */
	p[22] = 0x00;
	p[23] = 0x00;
	p += 24;
	memset(p, 0, 8);	/* timestamp */
	p += 8;
	*p++ = 0x64;		/* beacon interval 100 */
	*p++ = 0x00;
	*p++ = 0x01;		/* capability: ESS, no privacy */
	*p++ = 0x00;
	*p++ = 0x00;		/* SSID element id */
	*p++ = (uint8_t)g_ssid_len;
	memcpy(p, g_ssid, (size_t)g_ssid_len);
	p += g_ssid_len;
	*p++ = 0x01;		/* supported rates */
	*p++ = sizeof(rates);
	for (i = 0; i < (int)sizeof(rates); i++)
		*p++ = rates[i];
	*p++ = 0x03;		/* DS parameter set */
	*p++ = 0x01;
	*p++ = channel;
	return ((size_t)(p - buf));
}

static void
inject_beacon(void)
{
	uint8_t frame[128];
	size_t len;
	int i;

	len = build_beacon(frame, sizeof(frame), (uint8_t)g_beacon_ie_channel);
	if (len == 0)
		return;
	for (i = 0; i < 3; i++) {
		/*
		 * net80211 keeps RSSI in 0.5-dBm units and discards samples
		 * below -20 (ieee80211_node.h); -50 is not a usable value
		 * there and made every scan entry fail MATCH_RSSI.  A strong
		 * test value (10 dBm) keeps the fake BSS selectable.
		 */
		if (uwifi_genl_rx(g_genl, frame, len, 20, g_beacon_freq) != 0)
			g_stats.command_err++;
	}
}

static void
count_tx_frame(const struct uwifi_genl_event *ev)
{
	const uint8_t *frame;
	uint8_t fc0;

	if (ev->frame == NULL || ev->frame_len < 2)
		return;
	frame = ev->frame;
	fc0 = frame[0];
	if ((fc0 & 0x0c) == 0x00) {		/* management */
		switch (fc0 & 0xf0) {
		case 0xb0:			/* AUTH */
			g_stats.auth++;
			break;
		case 0x00:			/* ASSOC_REQ */
		case 0x20:			/* REASSOC_REQ */
			g_stats.assoc++;
			break;
		case 0x40:			/* PROBE_REQ */
			g_stats.probe++;
			break;
		default:
			g_stats.other_mgmt++;
			break;
		}
	} else if ((fc0 & 0x0c) == 0x08) {	/* data */
		g_stats.data++;
	}
}

static void
handle_event(struct uwifi_genl_event *ev)
{
	if (g_verbose)
		fprintf(stderr, "mock: ev cmd=%u len=%zu cookie=%llu\n",
		    (unsigned)ev->cmd, ev->frame_len,
		    (unsigned long long)ev->cookie);
	switch (ev->cmd) {
	case UWIFI_EVT_TX:
		g_stats.tx++;
		count_tx_frame(ev);
		/*
		 * Acknowledge before pacing: the point of the slow-receiver arm
		 * is a backed-up receive socket, not a full kernel txq.
		 */
		if (uwifi_genl_tx_done(g_genl, ev->cookie, 1, 0) != 0)
			g_stats.txdone_err++;
		break;
	case UWIFI_EVT_SCAN_START:
		g_stats.scan_start++;
		break;
	case UWIFI_EVT_SCAN_END:
		g_stats.scan_end++;
		break;
	case UWIFI_EVT_SCAN_CHAN:
	case UWIFI_EVT_SET_CHANNEL:
		g_stats.channel++;
		if (g_beacon_freq != 0 && ev->freq == g_beacon_freq)
			inject_beacon();
		break;
	case UWIFI_EVT_VIF_ADD:
		g_stats.vif_add++;
		break;
	case UWIFI_EVT_START:
		g_stats.start++;
		break;
	case UWIFI_EVT_BSS:
		g_stats.bss++;
		break;
	case UWIFI_EVT_STA_ADD:
		g_stats.sta_add++;
		break;
	default:
		g_stats.other_evt++;
		break;
	}
}

static void
pace(void)
{
	if (g_delay_ms > 0)
		sleep_ms((unsigned int)g_delay_ms);
	if (g_stall_every > 0) {
		g_since_stall++;
		if (g_since_stall >= g_stall_every) {
			g_since_stall = 0;
			g_stall_count++;
			if (g_stall_ms > 0)
				sleep_ms((unsigned int)g_stall_ms);
		}
	}
}

static int
channel_from_freq(uint32_t freq)
{
	if (freq >= 2412 && freq <= 2472)
		return ((int)(freq - 2407) / 5);
	return (0);
}

static void
usage(void)
{
	fprintf(stderr,
	    "usage: uwifi-genl-mock [--sanity] [--delay-ms N] "
	    "[--stall-ms N --stall-every N] [--rcvbuf N] [--beacon-freq N] "
	    "[--duration S] [--verbose]\n");
}

int
main(int argc, char **argv)
{
	static const struct option opts[] = {
		{ "sanity",	no_argument,		NULL, 's' },
		{ "delay-ms",	required_argument,	NULL, 'd' },
		{ "stall-ms",	required_argument,	NULL, 'S' },
		{ "stall-every", required_argument,	NULL, 'E' },
		{ "rcvbuf",	required_argument,	NULL, 'r' },
		{ "beacon-freq", required_argument,	NULL, 'f' },
		{ "duration",	required_argument,	NULL, 'D' },
		{ "verbose",	no_argument,		NULL, 'v' },
		{ "stats-on-exit", no_argument,		NULL, 'x' },
		{ NULL,		0,			NULL, 0 }
	};
	struct uwifi_genl_event ev;
	char err[256];
	int sanity = 0, ch, rcvbuf = 0;
	int start_ms;

	while ((ch = getopt_long(argc, argv, "", opts, NULL)) != -1) {
		switch (ch) {
		case 's':
			sanity = 1;
			break;
		case 'd':
			g_delay_ms = atoi(optarg);
			break;
		case 'S':
			g_stall_ms = atoi(optarg);
			break;
		case 'E':
			g_stall_every = atoi(optarg);
			break;
		case 'r':
			rcvbuf = atoi(optarg);
			break;
		case 'f':
			g_beacon_freq = (uint32_t)strtoul(optarg, NULL, 0);
			g_beacon_ie_channel = channel_from_freq(g_beacon_freq);
			break;
		case 'D':
			g_duration_s = atoi(optarg);
			break;
		case 'v':
			g_verbose = 1;
			break;
		case 'x':
			break;		/* stats are always printed on exit */
		default:
			usage();
			return (2);
		}
	}

	signal(SIGINT, on_stop);
	signal(SIGTERM, on_stop);
	signal(SIGUSR1, on_stats);

	g_genl = uwifi_genl_open(UWIFI_GENL_NAME, err, sizeof(err));
	if (g_genl == NULL) {
		fprintf(stderr, "mock: %s\n", err);
		return (1);
	}
	if (rcvbuf > 0) {
		if (setsockopt(uwifi_genl_fd(g_genl), SOL_SOCKET, SO_RCVBUF,
		    &rcvbuf, sizeof(rcvbuf)) < 0)
			fprintf(stderr, "mock: SO_RCVBUF: %s\n",
			    strerror(errno));
	}
	if (uwifi_genl_attach(g_genl, g_mock_mac) != 0) {
		fprintf(stderr, "mock: attach failed: %s\n", strerror(errno));
		uwifi_genl_close(g_genl);
		return (1);
	}

	if (sanity) {
		int actual = -1;
		socklen_t slen = sizeof(actual);

		(void)getsockopt(uwifi_genl_fd(g_genl), SOL_SOCKET,
		    SO_RCVBUF, &actual, &slen);
		printf("sanity: version=%s family=uwifi group=events fd=%d "
		    "rcvbuf=%d\n", MOCK_VERSION, uwifi_genl_fd(g_genl), actual);
		sleep_ms(200);
		(void)uwifi_genl_detach(g_genl);
		uwifi_genl_close(g_genl);
		return (0);
	}

	fprintf(stderr, "mock: ready delay=%dms stall=%dms/%d rcvbuf=%d "
	    "beacon_freq=%u\n", g_delay_ms, g_stall_ms, g_stall_every, rcvbuf,
	    g_beacon_freq);

	{
		struct timespec ts;

		(void)clock_gettime(CLOCK_MONOTONIC, &ts);
		start_ms = (int)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
	}

	while (!g_stop) {
		int r;
		struct timespec ts;
		int now_ms;

		if (g_stats_requested) {
			g_stats_requested = 0;
			dump_stats();
		}
#ifdef UWIFI_GENL_TEST_LEGACY_RECV
		r = uwifi_genl_recv_legacy(g_genl, &ev, 100);
#else
		r = uwifi_genl_recv(g_genl, &ev, 100);
#endif
		if (r == 1) {
			handle_event(&ev);
			pace();
		} else if (r < 0) {
			g_stats.recv_err++;
			if (r == -EINTR)
				continue;
			sleep_ms(10);
		}
		if (g_duration_s > 0) {
			(void)clock_gettime(CLOCK_MONOTONIC, &ts);
			now_ms = (int)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
			if (now_ms - start_ms >= g_duration_s * 1000)
				break;
		}
	}

	dump_stats();
	(void)uwifi_genl_detach(g_genl);
	uwifi_genl_close(g_genl);
	return (0);
}
