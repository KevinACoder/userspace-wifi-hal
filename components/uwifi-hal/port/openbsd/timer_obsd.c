/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * OpenBSD CMSIS-RTOS2 timer backend.
 *
 * OpenBSD has no POSIX timer_create()/timer_settime() (the syscalls are
 * UNIMPL) and does not declare struct sigevent, so the POSIX-timer based
 * implementation in ../posix/cmsis2.c cannot be built there.  This file
 * provides the same osTimer* API with one service thread:
 *
 *   - all timers live on a global list, ordered by absolute deadline;
 *   - the service thread waits on a CLOCK_MONOTONIC condvar until the
 *     earliest deadline, calls the callback outside the lock, then
 *     re-arms a periodic timer;
 *   - delete waits for a running callback, except when delete is called
 *     from that same callback (then the thread frees it after the call).
 *
 * Ticks are milliseconds, matching the rest of the POSIX port.
 */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <os/cmsis2/cmsis2.h>

struct os_timer {
	struct os_timer	*next;
	pthread_t	 callback_thread;
	uint64_t	 deadline_ms;	/* CLOCK_MONOTONIC, absolute */
	uint32_t	 period_ms;	/* 0 = one-shot */
	osTimerFunc_t	 func;
	void		*arg;
	int		 running;
	int		 in_callback;
	int		 delete_pending;
	char		 name[32];
};

static pthread_mutex_t	g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t	g_cond;
static pthread_once_t	g_once = PTHREAD_ONCE_INIT;
static pthread_t	g_thread;
static struct os_timer	*g_timers;

static uint64_t
now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void
deadline_to_ts(uint64_t deadline_ms, struct timespec *ts)
{
	ts->tv_sec = (time_t)(deadline_ms / 1000u);
	ts->tv_nsec = (long)(deadline_ms % 1000u) * 1000000L;
}

static void *
timer_service(void *arg)
{
	(void)arg;
	pthread_mutex_lock(&g_lock);
	for (;;) {
		struct os_timer *best = NULL, *t;
		uint64_t now, deadline = 0;
		osTimerFunc_t func;
		void *farg;

		for (t = g_timers; t != NULL; t = t->next) {
			if (!t->running)
				continue;
			if (best == NULL || t->deadline_ms < deadline) {
				best = t;
				deadline = t->deadline_ms;
			}
		}
		if (best == NULL) {
			pthread_cond_wait(&g_cond, &g_lock);
			continue;
		}
		now = now_ms();
		if (deadline > now) {
			struct timespec ts;

			deadline_to_ts(deadline, &ts);
			(void)pthread_cond_timedwait(&g_cond, &g_lock, &ts);
			continue;
		}
		if (best->period_ms != 0) {
			best->deadline_ms += best->period_ms;
			if (best->deadline_ms <= now)
				best->deadline_ms = now + best->period_ms;
		} else {
			best->running = 0;
		}
		best->in_callback = 1;
		best->callback_thread = pthread_self();
		func = best->func;
		farg = best->arg;
		pthread_mutex_unlock(&g_lock);
		if (func != NULL)
			func(farg);
		pthread_mutex_lock(&g_lock);
		best->in_callback = 0;
		if (best->delete_pending) {
			struct os_timer **pp;

			for (pp = &g_timers; *pp != NULL; pp = &(*pp)->next) {
				if (*pp == best) {
					*pp = best->next;
					break;
				}
			}
			free(best);
		}
		pthread_cond_broadcast(&g_cond);
	}
	return (NULL);
}

static void
timer_init_once(void)
{
	pthread_condattr_t ca;
	pthread_condattr_init(&ca);
	(void)pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
	(void)pthread_cond_init(&g_cond, &ca);
	pthread_condattr_destroy(&ca);
	if (pthread_create(&g_thread, NULL, timer_service, NULL) != 0)
		fprintf(stderr, "uwifi: cannot start timer service thread\n");
	else
		pthread_detach(g_thread);
}

osTimerId_t
osTimerNew(osTimerFunc_t func, osTimerType_t type, void *argument,
    const osTimerAttr_t *attr)
{
	struct os_timer *t;

	if (func == NULL)
		return (NULL);
	t = calloc(1, sizeof(*t));
	if (t == NULL)
		return (NULL);
	t->func = func;
	t->arg = argument;
	t->period_ms = (type == osTimerPeriodic) ? 1u : 0u;
	if (attr != NULL && attr->name != NULL)
		(void)strncpy(t->name, attr->name, sizeof(t->name) - 1);

	(void)pthread_once(&g_once, timer_init_once);
	pthread_mutex_lock(&g_lock);
	t->next = g_timers;
	g_timers = t;
	pthread_cond_broadcast(&g_cond);
	pthread_mutex_unlock(&g_lock);
	return (t);
}

osStatus_t
osTimerStart(osTimerId_t timer_id, uint32_t ticks)
{
	if (timer_id == NULL)
		return (osErrorParameter);
	if (ticks == 0)
		ticks = 1;
	pthread_mutex_lock(&g_lock);
	timer_id->deadline_ms = now_ms() + ticks;
	if (timer_id->period_ms != 0)
		timer_id->period_ms = ticks;
	timer_id->running = 1;
	pthread_cond_broadcast(&g_cond);
	pthread_mutex_unlock(&g_lock);
	return (osOK);
}

osStatus_t
osTimerStop(osTimerId_t timer_id)
{
	if (timer_id == NULL)
		return (osErrorParameter);
	pthread_mutex_lock(&g_lock);
	timer_id->running = 0;
	pthread_cond_broadcast(&g_cond);
	pthread_mutex_unlock(&g_lock);
	return (osOK);
}

osStatus_t
osTimerDelete(osTimerId_t timer_id)
{
	struct os_timer **pp;

	if (timer_id == NULL)
		return (osErrorParameter);
	pthread_mutex_lock(&g_lock);
	timer_id->running = 0;
	if (timer_id->in_callback &&
	    pthread_equal(timer_id->callback_thread, pthread_self())) {
		/* Called from its own callback: the service thread frees it. */
		timer_id->delete_pending = 1;
		pthread_mutex_unlock(&g_lock);
		return (osOK);
	}
	while (timer_id->in_callback)
		pthread_cond_wait(&g_cond, &g_lock);
	for (pp = &g_timers; *pp != NULL; pp = &(*pp)->next) {
		if (*pp == timer_id) {
			*pp = timer_id->next;
			break;
		}
	}
	pthread_cond_broadcast(&g_cond);
	pthread_mutex_unlock(&g_lock);
	free(timer_id);
	return (osOK);
}