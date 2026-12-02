/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Userspace side of the uwifi generic-netlink tunnel (FreeBSD).
 *
 * The kernel if_uwifi driver registers the "uwifi" family with one multicast
 * group ("events"); this client resolves the family and group through
 * nlctrl, joins the group, sends the user->kernel commands and parses the
 * kernel->user events.  Only the netlink wire format is shared with the
 * kernel; the protocol constants live in uwifi_genl.h.
 */
/*
 * The private header re-opens __BSD_VISIBLE (the build force-includes libc
 * headers with -include before this file) and defines struct uwifi_genl, so
 * it has to be the first include here.
 */
#include "uwifi_genl_client_internal.h"

#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "uwifi_genl.h"

#ifndef NLA_ALIGNTO
#define NLA_ALIGNTO 4
#endif
#ifndef NLA_ALIGN
#define NLA_ALIGN(len) (((len) + NLA_ALIGNTO - 1) & ~(NLA_ALIGNTO - 1))
#endif
#ifndef NLA_HDRLEN
#define NLA_HDRLEN ((int)sizeof(struct nlattr))
#endif
#ifndef NLA_TYPE_MASK
#define NLA_TYPE_MASK 0x3fff
#endif
#define UWIFI_NLA_DATA(a) ((void *)((char *)(a) + NLA_HDRLEN))
#define UWIFI_NLA_DATA_LEN(a) ((int)((a)->nla_len - NLA_HDRLEN))
#ifndef NLMSG_HDRLEN
#define NLMSG_HDRLEN ((int)NLMSG_ALIGN(sizeof(struct nlmsghdr)))
#endif
#ifndef GENL_HDRLEN
#define GENL_HDRLEN ((int)NL_ITEM_ALIGN(sizeof(struct genlmsghdr)))
#endif

static struct nlattr *
attr_find(void *data, int len, uint16_t type)
{
	struct nlattr *a = data;
	char *end = (char *)data + len;

	while ((char *)a + NLA_HDRLEN <= end && a->nla_len >= NLA_HDRLEN &&
	    (char *)a + a->nla_len <= end) {
		if ((a->nla_type & NLA_TYPE_MASK) == type)
			return (a);
		a = (struct nlattr *)((char *)a + NLA_ALIGN(a->nla_len));
	}
	return (NULL);
}

static int
genl_send(struct uwifi_genl *g, uint8_t cmd, const void *frame, size_t len,
    uint64_t cookie, int acked, int rc, const uint8_t *mac,
    int8_t rssi, uint32_t freq, uint8_t tid)
{
	uint8_t msg[4096];
	struct nlmsghdr *nh = (struct nlmsghdr *)msg;
	struct genlmsghdr *gh;
	struct nlattr *a;
	size_t off;
	int have_frame = frame != NULL && len != 0;
	int have_mac = mac != NULL;
	int have_rx = (cmd == UWIFI_CMD_RX);

	if (NLMSG_HDRLEN + GENL_HDRLEN + (have_frame ? NLA_ALIGN(NLA_HDRLEN + len) : 0) +
	    (have_mac ? NLA_ALIGN(NLA_HDRLEN + 6) : 0) +
	    (have_rx ? NLA_ALIGN(NLA_HDRLEN + 1) +
		NLA_ALIGN(NLA_HDRLEN + 4) : 0) + 64 > sizeof(msg))
		return (-EMSGSIZE);
	memset(msg, 0, sizeof(msg));
	nh->nlmsg_type = g->family;
	nh->nlmsg_flags = NLM_F_REQUEST;
	nh->nlmsg_seq = ++g->seq;
	nh->nlmsg_pid = (uint32_t)getpid();
	off = NLMSG_HDRLEN;
	gh = (struct genlmsghdr *)(msg + off);
	gh->cmd = cmd;
	gh->version = UWIFI_GENL_VERSION;
	gh->reserved = 0;
	off += GENL_HDRLEN;
	if (have_frame) {
		a = (struct nlattr *)(msg + off);
		a->nla_type = UWIFI_ATTR_FRAME;
		a->nla_len = NLA_HDRLEN + (uint16_t)len;
		memcpy(UWIFI_NLA_DATA(a), frame, len);
		off += NLA_ALIGN(a->nla_len);
	}
	if (have_mac) {
		a = (struct nlattr *)(msg + off);
		a->nla_type = UWIFI_ATTR_MAC;
		a->nla_len = NLA_HDRLEN + 6;
		memcpy(UWIFI_NLA_DATA(a), mac, 6);
		off += NLA_ALIGN(a->nla_len);
	}
	if (have_rx) {
		/*
		 * The kernel side keeps the RX metadata in separate
		 * attributes (rssi/freq); the original client left them out, so
		 * every received MPDU arrived with the kernel's default RSSI.
		 * net80211 discards RSSI below -20 and stores the rest in
		 * 0.5-dBm units, which made scan entries fail MATCH_RSSI and
		 * kept the automatic scan-to-join path from ever reaching
		 * AUTH.
		 */
		a = (struct nlattr *)(msg + off);
		a->nla_type = UWIFI_ATTR_RSSI;
		a->nla_len = NLA_HDRLEN + 1;
		*(int8_t *)UWIFI_NLA_DATA(a) = rssi;
		off += NLA_ALIGN(a->nla_len);
		a = (struct nlattr *)(msg + off);
		a->nla_type = UWIFI_ATTR_FREQ;
		a->nla_len = NLA_HDRLEN + 4;
		memcpy(UWIFI_NLA_DATA(a), &freq, 4);
		off += NLA_ALIGN(a->nla_len);
	}
	if (cmd == UWIFI_CMD_TX_DONE) {
		a = (struct nlattr *)(msg + off);
		a->nla_type = UWIFI_ATTR_COOKIE;
		a->nla_len = NLA_HDRLEN + 8;
		memcpy(UWIFI_NLA_DATA(a), &cookie, 8);
		off += NLA_ALIGN(a->nla_len);
		a = (struct nlattr *)(msg + off);
		a->nla_type = UWIFI_ATTR_ACKED;
		a->nla_len = NLA_HDRLEN + 1;
		*(uint8_t *)UWIFI_NLA_DATA(a) = (uint8_t)acked;
		off += NLA_ALIGN(a->nla_len);
		a = (struct nlattr *)(msg + off);
		a->nla_type = UWIFI_ATTR_RC;
		a->nla_len = NLA_HDRLEN + 1;
		*(int8_t *)UWIFI_NLA_DATA(a) = (int8_t)rc;
		off += NLA_ALIGN(a->nla_len);
	}
	if (cmd == UWIFI_CMD_BA_START) {
		a = (struct nlattr *)(msg + off);
		a->nla_type = UWIFI_ATTR_TID;
		a->nla_len = NLA_HDRLEN + 1;
		*(uint8_t *)UWIFI_NLA_DATA(a) = tid;
		off += NLA_ALIGN(a->nla_len);
	}
	nh->nlmsg_len = (uint32_t)off;
	return (send(g->fd, msg, off, 0) < 0 ? -errno : 0);
}

static int
resolve_family(struct uwifi_genl *g, const char *family, char *err,
    size_t errlen)
{
	uint8_t msg[512];
	struct nlmsghdr *nh = (struct nlmsghdr *)msg;
	struct genlmsghdr *gh;
	struct nlattr *a;
	char namebuf[64];
	size_t off;
	struct pollfd pfd;
	ssize_t n;
	struct nlmsghdr *rnh;
	struct nlattr *fid, *groups, *grp;
	int len, glen;

	memset(msg, 0, sizeof(msg));
	nh->nlmsg_type = GENL_ID_CTRL;
	nh->nlmsg_flags = NLM_F_REQUEST;
	nh->nlmsg_seq = ++g->seq;
	gh = (struct genlmsghdr *)(msg + NLMSG_HDRLEN);
	gh->cmd = CTRL_CMD_GETFAMILY;
	gh->version = 1;
	off = NLMSG_HDRLEN + GENL_HDRLEN;
	a = (struct nlattr *)(msg + off);
	a->nla_type = CTRL_ATTR_FAMILY_NAME;
	a->nla_len = NLA_HDRLEN + (uint16_t)(strlen(family) + 1);
	memcpy(UWIFI_NLA_DATA(a), family, strlen(family) + 1);
	off += NLA_ALIGN(a->nla_len);
	nh->nlmsg_len = (uint32_t)off;
	if (send(g->fd, msg, off, 0) < 0) {
		snprintf(err, errlen, "netlink send: %s", strerror(errno));
		return (-1);
	}
	pfd.fd = g->fd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	if (poll(&pfd, 1, 2000) <= 0) {
		snprintf(err, errlen, "netlink: no family reply");
		return (-1);
	}
	n = recv(g->fd, g->buf, sizeof(g->buf), 0);
	if (n <= 0) {
		snprintf(err, errlen, "netlink recv: %s", strerror(errno));
		return (-1);
	}
	rnh = (struct nlmsghdr *)g->buf;
	if (rnh->nlmsg_type == NLMSG_ERROR) {
		snprintf(err, errlen, "netlink: family %s error", family);
		return (-1);
	}
	gh = (struct genlmsghdr *)(g->buf + NLMSG_HDRLEN);
	if (gh->cmd != CTRL_CMD_NEWFAMILY) {
		snprintf(err, errlen, "netlink: unexpected ctrl reply");
		return (-1);
	}
	len = (int)rnh->nlmsg_len - NLMSG_HDRLEN - GENL_HDRLEN;
	fid = attr_find((char *)gh + GENL_HDRLEN, len, CTRL_ATTR_FAMILY_ID);
	if (fid == NULL || UWIFI_NLA_DATA_LEN(fid) < 2) {
		snprintf(err, errlen, "netlink: family id missing");
		return (-1);
	}
	g->family = *(uint16_t *)UWIFI_NLA_DATA(fid);
	groups = attr_find((char *)gh + GENL_HDRLEN, len,
	    CTRL_ATTR_MCAST_GROUPS);
	if (groups == NULL) {
		snprintf(err, errlen, "netlink: no multicast groups");
		return (-1);
	}
	glen = UWIFI_NLA_DATA_LEN(groups);
	grp = UWIFI_NLA_DATA(groups);
	while (glen >= NLA_HDRLEN) {
		struct nlattr *gid, *gname;

		if (grp->nla_len < NLA_HDRLEN ||
		    (int)grp->nla_len > glen)
			break;
		if ((grp->nla_type & NLA_TYPE_MASK) ==
		    CTRL_ATTR_MCAST_GRP_UNSPEC + 1) {
			gid = attr_find(UWIFI_NLA_DATA(grp),
			    UWIFI_NLA_DATA_LEN(grp), CTRL_ATTR_MCAST_GRP_ID);
			gname = attr_find(UWIFI_NLA_DATA(grp),
			    UWIFI_NLA_DATA_LEN(grp),
			    CTRL_ATTR_MCAST_GRP_NAME);
			if (gid != NULL && gname != NULL &&
			    UWIFI_NLA_DATA_LEN(gname) > 0) {
				size_t nl = (size_t)UWIFI_NLA_DATA_LEN(gname);
				if (nl > sizeof(namebuf) - 1)
					nl = sizeof(namebuf) - 1;
				memcpy(namebuf, UWIFI_NLA_DATA(gname), nl);
				namebuf[nl] = '\0';
				if (strcmp(namebuf, UWIFI_GENL_MCGRP) == 0) {
					g->group = *(uint32_t *)UWIFI_NLA_DATA(
					    gid);
					return (0);
				}
			}
		}
		glen -= NLA_ALIGN(grp->nla_len);
		grp = (struct nlattr *)((char *)grp + NLA_ALIGN(grp->nla_len));
	}
	snprintf(err, errlen, "netlink: multicast group %s missing",
	    UWIFI_GENL_MCGRP);
	return (-1);
}

struct uwifi_genl *
uwifi_genl_open(const char *family, char *err, size_t errlen)
{
	struct uwifi_genl *g;
	struct sockaddr_nl sa;
	int one = 1;

	g = calloc(1, sizeof(*g));
	if (g == NULL) {
		snprintf(err, errlen, "out of memory");
		return (NULL);
	}
	g->fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_GENERIC);
	if (g->fd < 0) {
		snprintf(err, errlen, "netlink socket: %s", strerror(errno));
		free(g);
		return (NULL);
	}
	/*
	 * The kernel side (nl_send()) silently drops a multicast message when
	 * the receiver's socket buffer is full.  A scan/wpa retry burst can
	 * queue TX events faster than this process drains them; the lost ones
	 * are frames net80211 believes were transmitted (AUTH included), which
	 * leaves association stuck in ASSOCIATING/SCANNING.  Keep a lot of
	 * slack here so bursts are absorbed instead of dropped.
	 */
	{
		int rcvbuf = 4 * 1024 * 1024;
		socklen_t slen = sizeof(g->stats.rcvbuf);

		g->stats.rcvbuf = -1;
		if (setsockopt(g->fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf,
		    sizeof(rcvbuf)) < 0)
			fprintf(stderr, "netlink: SO_RCVBUF: %s\n",
			    strerror(errno));
		/* Record what the kernel actually reserved, not what we asked. */
		(void)getsockopt(g->fd, SOL_SOCKET, SO_RCVBUF,
		    &g->stats.rcvbuf, &slen);
	}
	memset(&sa, 0, sizeof(sa));
	sa.nl_family = AF_NETLINK;
	sa.nl_pid = (uint32_t)getpid();
	sa.nl_groups = 0;
	if (bind(g->fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		snprintf(err, errlen, "netlink bind: %s", strerror(errno));
		close(g->fd);
		free(g);
		return (NULL);
	}
	(void)one;
	if (resolve_family(g, family, err, errlen) != 0) {
		close(g->fd);
		free(g);
		return (NULL);
	}
	if (setsockopt(g->fd, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP, &g->group,
	    sizeof(g->group)) < 0) {
		snprintf(err, errlen, "netlink join: %s", strerror(errno));
		close(g->fd);
		free(g);
		return (NULL);
	}
	return (g);
}

void
uwifi_genl_close(struct uwifi_genl *g)
{
	if (g == NULL)
		return;
	if (g->fd >= 0)
		close(g->fd);
	free(g);
}

int
uwifi_genl_fd(const struct uwifi_genl *g)
{
	return (g != NULL ? g->fd : -1);
}

int
uwifi_genl_attach(struct uwifi_genl *g, const uint8_t mac[6])
{
	return (genl_send(g, UWIFI_CMD_ATTACH, NULL, 0, 0, 0, 0, mac, 0, 0, 0));
}

int
uwifi_genl_detach(struct uwifi_genl *g)
{
	return (genl_send(g, UWIFI_CMD_DETACH, NULL, 0, 0, 0, 0, NULL, 0, 0, 0));
}

int
uwifi_genl_rx(struct uwifi_genl *g, const void *frame, size_t len,
    int8_t rssi, uint32_t freq)
{
	return (genl_send(g, UWIFI_CMD_RX, frame, len, 0, 0, 0, NULL,
	    rssi, freq, 0));
}

/*
 * Ask net80211 to start a TX block-ack session for one peer/TID.  This is the
 * driver-initiated start mac80211 offers its drivers: the port's own transmit
 * queue asks for the session, and the kernel's ADDBA state machine (timers,
 * retries, refusal handling) sends the request.  The outcome arrives as a BA
 * event, not as this call's return value.
 */
int
uwifi_genl_ba_start(struct uwifi_genl *g, const uint8_t mac[6], uint8_t tid)
{
	return (genl_send(g, UWIFI_CMD_BA_START, NULL, 0, 0, 0, 0, mac, 0, 0,
	    tid));
}

int
uwifi_genl_tx_done(struct uwifi_genl *g, uint64_t cookie, int acked, int rc)
{
	return (genl_send(g, UWIFI_CMD_TX_DONE, NULL, 0, cookie, acked, rc,
	    NULL, 0, 0, 0));
}

/*
 * Decode one netlink message into an event.  Returns 1 on success, 0 when the
 * message is too short to carry a generic-netlink header.  Attribute parsing
 * tolerates missing attributes: the caller decides what a missing frame means.
 */
int
uwifi_genl_parse_event(struct nlmsghdr *nh, struct uwifi_genl_event *ev)
{
	struct genlmsghdr *gh;
	struct nlattr *a;
	int len;

	if (nh->nlmsg_len < NLMSG_HDRLEN + GENL_HDRLEN)
		return (0);
	gh = (struct genlmsghdr *)(void *)((char *)nh + NLMSG_HDRLEN);
	len = (int)nh->nlmsg_len - NLMSG_HDRLEN - GENL_HDRLEN;
	memset(ev, 0, sizeof(*ev));
	ev->cmd = gh->cmd;
	a = attr_find((char *)gh + GENL_HDRLEN, len, UWIFI_ATTR_FRAME);
	if (a != NULL) {
		ev->frame = UWIFI_NLA_DATA(a);
		ev->frame_len = (size_t)UWIFI_NLA_DATA_LEN(a);
	}
	a = attr_find((char *)gh + GENL_HDRLEN, len, UWIFI_ATTR_COOKIE);
	if (a != NULL && UWIFI_NLA_DATA_LEN(a) >= 8)
		ev->cookie = *(uint64_t *)UWIFI_NLA_DATA(a);
	a = attr_find((char *)gh + GENL_HDRLEN, len, UWIFI_ATTR_FREQ);
	if (a != NULL && UWIFI_NLA_DATA_LEN(a) >= 4)
		ev->freq = *(uint32_t *)UWIFI_NLA_DATA(a);
	a = attr_find((char *)gh + GENL_HDRLEN, len, UWIFI_ATTR_FLAGS);
	if (a != NULL && UWIFI_NLA_DATA_LEN(a) >= 4)
		ev->flags = *(uint32_t *)UWIFI_NLA_DATA(a);
	a = attr_find((char *)gh + GENL_HDRLEN, len, UWIFI_ATTR_DWELL);
	if (a != NULL && UWIFI_NLA_DATA_LEN(a) >= 4)
		ev->dwell = *(uint32_t *)UWIFI_NLA_DATA(a);
	a = attr_find((char *)gh + GENL_HDRLEN, len, UWIFI_ATTR_RATE);
	if (a != NULL && UWIFI_NLA_DATA_LEN(a) >= 2)
		ev->rate = *(uint16_t *)UWIFI_NLA_DATA(a);
	a = attr_find((char *)gh + GENL_HDRLEN, len, UWIFI_ATTR_VIF_TYPE);
	if (a != NULL && UWIFI_NLA_DATA_LEN(a) >= 1)
		ev->vif_type = *(uint8_t *)UWIFI_NLA_DATA(a);
	a = attr_find((char *)gh + GENL_HDRLEN, len, UWIFI_ATTR_STATE);
	if (a != NULL && UWIFI_NLA_DATA_LEN(a) >= 1)
		ev->state = *(uint8_t *)UWIFI_NLA_DATA(a);
	a = attr_find((char *)gh + GENL_HDRLEN, len, UWIFI_ATTR_AID);
	if (a != NULL && UWIFI_NLA_DATA_LEN(a) >= 2)
		ev->aid = *(uint16_t *)UWIFI_NLA_DATA(a);
	a = attr_find((char *)gh + GENL_HDRLEN, len, UWIFI_ATTR_STA_RATES);
	if (a != NULL && UWIFI_NLA_DATA_LEN(a) >= 2)
		ev->sta_rates = *(uint16_t *)UWIFI_NLA_DATA(a);
	a = attr_find((char *)gh + GENL_HDRLEN, len, UWIFI_ATTR_HT_CAP);
	if (a != NULL && UWIFI_NLA_DATA_LEN(a) >= 2)
		ev->ht_cap = *(uint16_t *)UWIFI_NLA_DATA(a);
	a = attr_find((char *)gh + GENL_HDRLEN, len, UWIFI_ATTR_HT_MCS);
	if (a != NULL && UWIFI_NLA_DATA_LEN(a) >= 4)
		ev->ht_mcs = *(uint32_t *)UWIFI_NLA_DATA(a);
	a = attr_find((char *)gh + GENL_HDRLEN, len, UWIFI_ATTR_HT_PARAM);
	if (a != NULL && UWIFI_NLA_DATA_LEN(a) >= 1)
		ev->ht_param = *(uint8_t *)UWIFI_NLA_DATA(a);
	a = attr_find((char *)gh + GENL_HDRLEN, len, UWIFI_ATTR_MAC);
	if (a != NULL && UWIFI_NLA_DATA_LEN(a) >= 6)
		memcpy(ev->mac, UWIFI_NLA_DATA(a), 6);
	a = attr_find((char *)gh + GENL_HDRLEN, len, UWIFI_ATTR_BSSID);
	if (a != NULL && UWIFI_NLA_DATA_LEN(a) >= 6)
		memcpy(ev->bssid, UWIFI_NLA_DATA(a), 6);
	/* version 4: the A-MPDU/AP-semantics attributes.  Each is optional so a
	 * truncated event degrades to a zeroed field instead of a parse error;
	 * the consumers (bridge TX, BA mirror, AP lifecycle) each have a safe
	 * default for "the kernel did not say". */
	a = attr_find((char *)gh + GENL_HDRLEN, len, UWIFI_ATTR_TID);
	if (a != NULL && UWIFI_NLA_DATA_LEN(a) >= 1)
		ev->tid = *(uint8_t *)UWIFI_NLA_DATA(a);
	a = attr_find((char *)gh + GENL_HDRLEN, len, UWIFI_ATTR_BA_OP);
	if (a != NULL && UWIFI_NLA_DATA_LEN(a) >= 1)
		ev->ba_op = *(uint8_t *)UWIFI_NLA_DATA(a);
	a = attr_find((char *)gh + GENL_HDRLEN, len, UWIFI_ATTR_BA_STATUS);
	if (a != NULL && UWIFI_NLA_DATA_LEN(a) >= 2)
		ev->ba_status = *(uint16_t *)UWIFI_NLA_DATA(a);
	a = attr_find((char *)gh + GENL_HDRLEN, len, UWIFI_ATTR_BA_BUFSIZ);
	if (a != NULL && UWIFI_NLA_DATA_LEN(a) >= 2)
		ev->ba_bufsiz = *(uint16_t *)UWIFI_NLA_DATA(a);
	a = attr_find((char *)gh + GENL_HDRLEN, len, UWIFI_ATTR_INTVAL);
	if (a != NULL && UWIFI_NLA_DATA_LEN(a) >= 2)
		ev->intval = *(uint16_t *)UWIFI_NLA_DATA(a);
	a = attr_find((char *)gh + GENL_HDRLEN, len, UWIFI_ATTR_TIM_OFFSET);
	if (a != NULL && UWIFI_NLA_DATA_LEN(a) >= 2)
		ev->tim_offset = *(uint16_t *)UWIFI_NLA_DATA(a);
	a = attr_find((char *)gh + GENL_HDRLEN, len, UWIFI_ATTR_DTIM);
	if (a != NULL && UWIFI_NLA_DATA_LEN(a) >= 1)
		ev->dtim = *(uint8_t *)UWIFI_NLA_DATA(a);
	a = attr_find((char *)gh + GENL_HDRLEN, len, UWIFI_ATTR_SSID);
	if (a != NULL && UWIFI_NLA_DATA_LEN(a) > 0) {
		int sl = UWIFI_NLA_DATA_LEN(a);

		if (sl > (int)sizeof(ev->ssid))
			sl = (int)sizeof(ev->ssid);
		memcpy(ev->ssid, UWIFI_NLA_DATA(a), (size_t)sl);
		ev->ssid_len = (uint8_t)sl;
	}
	a = attr_find((char *)gh + GENL_HDRLEN, len, UWIFI_ATTR_HT_FLAGS);
	if (a != NULL && UWIFI_NLA_DATA_LEN(a) >= 4)
		ev->ht_flags = *(uint32_t *)UWIFI_NLA_DATA(a);
	a = attr_find((char *)gh + GENL_HDRLEN, len, UWIFI_ATTR_EDCA);
	if (a != NULL && UWIFI_NLA_DATA_LEN(a) >=
	    (int)(4 * sizeof(struct uwifi_edca)))
		memcpy(ev->edca, UWIFI_NLA_DATA(a), 4 * sizeof(struct uwifi_edca));
	return (1);
}

int
uwifi_genl_count_batch(const struct uwifi_genl *g)
{
	const struct nlmsghdr *nh;
	int off = 0, n = 0, msg_len;

	while (off + (int)NLMSG_HDRLEN <= g->buf_len) {
		nh = (const struct nlmsghdr *)(const void *)(g->buf + off);
		msg_len = (int)nh->nlmsg_len;
		if (msg_len < (int)NLMSG_HDRLEN ||
		    msg_len > g->buf_len - off)
			break;
		n++;
		off += (int)NLMSG_ALIGN(msg_len);
	}
	return (n);
}

static int
uwifi_genl_recv_batched(struct uwifi_genl *g, struct uwifi_genl_event *ev,
    int timeout_ms)
{
	struct pollfd pfd;
	struct nlmsghdr *nh;
	ssize_t n;
	int pr;

	if (g == NULL || ev == NULL)
		return (-EINVAL);
	/*
	 * Serve one message per call and keep the rest of the batch in buf.
	 * A single netlink recv can carry several messages; the previous code
	 * parsed only the first one and discarded the remainder, which made
	 * roughly two out of three TX events disappear under a burst.
	 */
	for (;;) {
		while (g->buf_off < g->buf_len) {
			int off = g->buf_off;
			int avail = g->buf_len - off;
			int msg_len;

			if (avail < (int)NLMSG_HDRLEN) {
				g->stats.parse_err++;
				g->buf_off = g->buf_len;
				break;
			}
			nh = (struct nlmsghdr *)(void *)(g->buf + off);
			msg_len = (int)nh->nlmsg_len;
			if (msg_len < (int)NLMSG_HDRLEN ||
			    msg_len > avail) {
				/*
				 * A short or overlong length cannot be
				 * resynchronised inside the same batch; drop
				 * the rest and account for it instead of
				 * misparsing live data.
				 */
				g->stats.parse_err++;
				g->buf_off = g->buf_len;
				break;
			}
			g->buf_off = off + (int)NLMSG_ALIGN(msg_len);
			if (nh->nlmsg_type == NLMSG_ERROR ||
			    nh->nlmsg_type != g->family) {
				g->stats.skipped++;
				continue;
			}
			if (uwifi_genl_parse_event(nh, ev) != 1) {
				g->stats.parse_err++;
				continue;
			}
			g->stats.ev_recv++;
			return (1);
		}

		pfd.fd = g->fd;
		pfd.events = POLLIN;
		pfd.revents = 0;
		pr = poll(&pfd, 1, timeout_ms);
		if (pr == 0)
			return (0);
		if (pr < 0) {
			if (errno == EINTR)
				return (0);
			g->stats.recv_err++;
			return (-errno);
		}
		n = recv(g->fd, g->buf, sizeof(g->buf), 0);
		g->stats.recv_calls++;
		if (n <= 0) {
			if (n < 0 && errno != EINTR) {
				g->stats.recv_err++;
				return (-errno);
			}
			return (0);
		}
		g->buf_len = (int)n;
		g->buf_off = 0;
		g->buf_msgs = uwifi_genl_count_batch(g);
		g->stats.recv_batches++;
		if (g->buf_msgs > 1)
			g->stats.multi_batches++;
		if ((uint64_t)g->buf_msgs > g->stats.max_batch)
			g->stats.max_batch = (uint64_t)g->buf_msgs;
	}
}

int
uwifi_genl_recv(struct uwifi_genl *g, struct uwifi_genl_event *ev,
    int timeout_ms)
{

	return (uwifi_genl_recv_batched(g, ev, timeout_ms));
}

void
uwifi_genl_get_stats(const struct uwifi_genl *g,
    struct uwifi_genl_stats *out)
{
	if (out == NULL)
		return;
	if (g == NULL) {
		memset(out, 0, sizeof(*out));
		out->rcvbuf = -1;
		return;
	}
	*out = g->stats;
}
