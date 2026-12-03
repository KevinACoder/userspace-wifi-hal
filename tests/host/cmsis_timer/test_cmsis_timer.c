/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Host contract test for the OpenBSD CMSIS timer backend.  The backend is
 * plain POSIX, so it can be exercised on the development host even though
 * it is only built for OpenBSD.
 */
#define _POSIX_C_SOURCE 200809L

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include <os/cmsis2/cmsis2.h>

static volatile unsigned int once_count;
static volatile unsigned int periodic_count;
static volatile unsigned int self_delete_count;
static osTimerId_t self_delete_timer;

static void
sleep_ms(unsigned int ms)
{
	struct timespec ts;

	ts.tv_sec = ms / 1000u;
	ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
	(void)nanosleep(&ts, NULL);
}

static void
once_cb(void *arg)
{
	(void)arg;
	once_count++;
}

static void
periodic_cb(void *arg)
{
	(void)arg;
	periodic_count++;
}

static void
self_delete_cb(void *arg)
{
	(void)arg;
	self_delete_count++;
	if (self_delete_timer != NULL) {
		(void)osTimerStop(self_delete_timer);
		(void)osTimerDelete(self_delete_timer);
		self_delete_timer = NULL;
	}
}

int
main(void)
{
	osTimerId_t t;

	/* one-shot */
	t = osTimerNew(once_cb, osTimerOnce, NULL, NULL);
	if (t == NULL) {
		fprintf(stderr, "osTimerNew(once) failed\n");
		return 1;
	}
	if (osTimerStart(t, 50) != osOK) {
		fprintf(stderr, "osTimerStart(once) failed\n");
		return 1;
	}
	sleep_ms(250);
	if (once_count != 1) {
		fprintf(stderr, "once: count=%u expected 1\n", once_count);
		return 1;
	}
	if (osTimerDelete(t) != osOK) {
		fprintf(stderr, "osTimerDelete(once) failed\n");
		return 1;
	}

	/* periodic */
	t = osTimerNew(periodic_cb, osTimerPeriodic, NULL, NULL);
	if (t == NULL) {
		fprintf(stderr, "osTimerNew(periodic) failed\n");
		return 1;
	}
	periodic_count = 0;
	if (osTimerStart(t, 20) != osOK) {
		fprintf(stderr, "osTimerStart(periodic) failed\n");
		return 1;
	}
	sleep_ms(250);
	if (osTimerStop(t) != osOK) {
		fprintf(stderr, "osTimerStop(periodic) failed\n");
		return 1;
	}
	if (periodic_count < 3) {
		fprintf(stderr, "periodic: count=%u expected >=3\n",
		    periodic_count);
		return 1;
	}
	{
		unsigned int frozen = periodic_count;

		sleep_ms(120);
		if (periodic_count != frozen) {
			fprintf(stderr, "periodic: fired after stop (%u -> %u)\n",
			    frozen, periodic_count);
			return 1;
		}
	}
	if (osTimerDelete(t) != osOK) {
		fprintf(stderr, "osTimerDelete(periodic) failed\n");
		return 1;
	}

	/* delete from inside the callback */
	self_delete_timer = osTimerNew(self_delete_cb, osTimerPeriodic,
	    NULL, NULL);
	if (self_delete_timer == NULL) {
		fprintf(stderr, "osTimerNew(self-delete) failed\n");
		return 1;
	}
	self_delete_count = 0;
	if (osTimerStart(self_delete_timer, 20) != osOK) {
		fprintf(stderr, "osTimerStart(self-delete) failed\n");
		return 1;
	}
	sleep_ms(250);
	if (self_delete_count < 1 || self_delete_timer != NULL) {
		fprintf(stderr, "self-delete: count=%u timer=%p\n",
		    self_delete_count, (void *)self_delete_timer);
		return 1;
	}

	printf("cmsis timer: OK (once=1 periodic>=3 self-delete=%u)\n",
	    self_delete_count);
	return 0;
}