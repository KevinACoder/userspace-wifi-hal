/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * uwifi-cdev-echo -- transport self-test for the OpenBSD /dev/uwifi tunnel.
 *
 * Opens the tunnel, attaches, then sends 1000 ECHO commands and checks that
 * the kernel returns every one of them, in order, with the same sequence
 * number and payload.  The device is single-open: stop the bridge daemon
 * before running this (and start it again afterwards).
 *
 * Exit status: 0 when all 1000 round trips match, 1 on any failure.
 *
 * Build (links the transport client only, no HAL):
 *   cc -std=gnu11 -Wall -Wextra -Werror -Iinclude -Iadapters/openbsd \
 *       -o uwifi-cdev-echo tools/uwifi-cdev-echo.c \
 *       adapters/openbsd/uwifi_cdev_client.c -lpthread
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "uwifi_cdev_client.h"

#define ECHO_COUNT	1000
#define ECHO_PAYLOAD	32
#define ECHO_TIMEOUT_MS	2000

static void
echo_fill(uint8_t *data, size_t len, uint32_t seq)
{
	size_t i;

	for (i = 0; i < len; i++)
		data[i] = (uint8_t)(seq * 31u + (uint32_t)i * 7u + 0xa5u);
}

static const char *
err_text(int rc)
{
	return (strerror(rc < 0 ? -rc : rc));
}

int
main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : NULL;
	struct uwifi_cdev *g;
	struct uwifi_cdev_event ev;
	uint8_t mac[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };
	char err[256];
	unsigned int ignored = 0;
	struct timespec t0, t1;
	double elapsed_ms, per_rt_us;
	uint32_t seq;
	int rc;

	g = uwifi_cdev_open(path, err, sizeof(err));
	if (g == NULL) {
		fprintf(stderr, "echo: %s\n", err);
		return (1);
	}
	rc = uwifi_cdev_attach(g, mac);
	if (rc != 0) {
		fprintf(stderr, "echo: attach: %s\n", err_text(rc));
		uwifi_cdev_close(g);
		return (1);
	}
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (seq = 0; seq < ECHO_COUNT; seq++) {
		uint8_t payload[ECHO_PAYLOAD];

		echo_fill(payload, sizeof(payload), seq);
		rc = uwifi_cdev_echo(g, seq, payload, sizeof(payload));
		if (rc != 0) {
			fprintf(stderr, "echo: send seq=%u: %s\n",
			    (unsigned)seq, err_text(rc));
			uwifi_cdev_close(g);
			return (1);
		}
		for (;;) {
			rc = uwifi_cdev_recv(g, &ev, ECHO_TIMEOUT_MS);
			if (rc < 0) {
				fprintf(stderr, "echo: recv seq=%u: %s\n",
				    (unsigned)seq, err_text(rc));
				uwifi_cdev_close(g);
				return (1);
			}
			if (rc == 0) {
				fprintf(stderr,
				    "echo: timeout waiting for seq=%u\n",
				    (unsigned)seq);
				uwifi_cdev_close(g);
				return (1);
			}
			if (ev.type != UWIFI_CDEV_EVT_ECHO) {
				/* An unexpected but valid event does not break the
				 * round-trip check; note it and wait for ours. */
				ignored++;
				continue;
			}
			if (ev.seq != seq) {
				fprintf(stderr,
				    "echo: out of order: wanted seq=%u got "
				    "seq=%u\n", (unsigned)seq,
				    (unsigned)ev.seq);
				uwifi_cdev_close(g);
				return (1);
			}
			if (ev.frame_len != sizeof(payload) ||
			    memcmp(ev.frame, payload, sizeof(payload)) != 0) {
				fprintf(stderr,
				    "echo: payload mismatch at seq=%u "
				    "(len=%zu)\n", (unsigned)seq,
				    ev.frame_len);
				uwifi_cdev_close(g);
				return (1);
			}
			break;
		}
	}
	clock_gettime(CLOCK_MONOTONIC, &t1);
	elapsed_ms = (double)(t1.tv_sec - t0.tv_sec) * 1000.0 +
	    (double)(t1.tv_nsec - t0.tv_nsec) / 1000000.0;
	per_rt_us = elapsed_ms * 1000.0 / ECHO_COUNT;
	(void)uwifi_cdev_detach(g);
	uwifi_cdev_close(g);
	if (ignored != 0)
		fprintf(stderr, "echo: ignored %u non-echo events\n", ignored);
	printf("ECHO_OK n=%d elapsed_ms=%.1f per_rt_us=%.1f\n", ECHO_COUNT,
	    elapsed_ms, per_rt_us);
	return (0);
}