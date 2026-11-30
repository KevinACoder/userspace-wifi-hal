/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Private interface of the uwifi generic-netlink client.
 *
 * The client's receive buffer and bookkeeping live in struct uwifi_genl.  The
 * product client parses every message of a batch (see uwifi_genl_client.c);
 * the hardware-independent A/B fixture in tests/freebsd/genl_mock keeps the
 * pre-fix single-message parser and reuses the same struct and decode helper
 * from here, so no test-only branch is needed in the product translation unit.
 *
 * This header is not part of the client API and must not be installed.
 */
#ifndef UWIFI_GENL_CLIENT_INTERNAL_H
#define UWIFI_GENL_CLIENT_INTERNAL_H

/*
 * The POSIX feature-test macro is set globally by the build; the FreeBSD
 * netlink constants (AF_NETLINK, sockaddr_nl) live behind __BSD_VISIBLE, so
 * re-open the BSD namespace before the system headers.  This has to happen
 * before any system header is included by the translation unit that uses this
 * header, which is why the implementation files include it first.
 */
#if defined(__FreeBSD__) && defined(_POSIX_C_SOURCE)
#undef _POSIX_C_SOURCE
#endif
#if defined(__FreeBSD__)
#undef __BSD_VISIBLE
#define __BSD_VISIBLE 1
#endif

#include <sys/socket.h>
#include <sys/types.h>

#include <netlink/netlink.h>
#include <netlink/netlink_generic.h>

#include <stdint.h>

#include "uwifi_genl_client.h"

/* One recv(2) may return several netlink messages; these fields keep the
 * unread tail between calls.  The old code treated the whole datagram as one
 * message and silently threw every message after the first away, which is how
 * AUTH events went missing while probe requests got through. */
struct uwifi_genl {
	int		fd;
	uint16_t	family;
	uint32_t	group;
	uint32_t	seq;
	uint8_t		buf[8192];
	int		buf_len;	/* bytes in buf from the last recv */
	int		buf_off;	/* next unparsed message offset */
	int		buf_msgs;	/* messages counted in buf */
	struct uwifi_genl_stats	stats;
};

/*
 * Decode one netlink message into an event.  Returns 1 on success, 0 when the
 * message is too short to carry a generic-netlink header.  Attribute parsing
 * tolerates missing attributes: the caller decides what a missing frame means.
 */
int uwifi_genl_parse_event(struct nlmsghdr *nh, struct uwifi_genl_event *ev);

/* Count the complete messages in the client's current receive buffer. */
int uwifi_genl_count_batch(const struct uwifi_genl *g);

#endif /* UWIFI_GENL_CLIENT_INTERNAL_H */
