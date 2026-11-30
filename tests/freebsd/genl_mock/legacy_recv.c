/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Pre-fix single-message netlink receive path, kept only as a hardware-free
 * A/B fixture for the uwifi genl bridge.
 *
 * The product client (adapters/freebsd/genl/uwifi_genl_client.c) parses every
 * message in a recv(2) batch; this file reproduces the old behaviour - one
 * recv(2), parse the first nlmsghdr, discard the rest of the datagram - so the
 * board can compare both receive paths against the same if_uwifi module
 * without a radio.  It is linked only into uwifi-genl-mock-legacy and is not
 * part of any product binary.
 */
#include "uwifi_genl_client_internal.h"

#include <errno.h>
#include <poll.h>

int
uwifi_genl_recv_legacy(struct uwifi_genl *g, struct uwifi_genl_event *ev,
    int timeout_ms)
{
	struct pollfd pfd;
	struct nlmsghdr *nh;
	ssize_t n;

	pfd.fd = g->fd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	if (poll(&pfd, 1, timeout_ms) <= 0)
		return (0);
	n = recv(g->fd, g->buf, sizeof(g->buf), 0);
	g->stats.recv_calls++;
	if (n <= 0) {
		if (n < 0 && errno == EINTR)
			return (0);
		g->stats.recv_err++;
		return (n == 0 ? 0 : -errno);
	}
	g->buf_len = (int)n;
	g->buf_off = (int)n;
	g->buf_msgs = uwifi_genl_count_batch(g);
	g->stats.recv_batches++;
	if (g->buf_msgs > 1)
		g->stats.multi_batches++;
	if ((uint64_t)g->buf_msgs > g->stats.max_batch)
		g->stats.max_batch = (uint64_t)g->buf_msgs;
	nh = (struct nlmsghdr *)(void *)g->buf;
	if (nh->nlmsg_type == NLMSG_ERROR || nh->nlmsg_type != g->family) {
		g->stats.skipped++;
		return (0);
	}
	if (uwifi_genl_parse_event(nh, ev) != 1) {
		g->stats.parse_err++;
		return (0);
	}
	g->stats.ev_recv++;
	return (1);
}
