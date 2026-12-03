/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * POSIX implementation of the CMSIS-RTOS2 subset used by the imported
 * LinuxKPI-compatible driver layer.  Ticks are milliseconds.
 *
 * This file is deliberately boring: pthreads, POSIX semaphores, POSIX timers
 * and a condvar message queue.  No HAL code calls it directly; the imported
 * LinuxKPI core does, which keeps the OS-specific surface in one place.
 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <os/cmsis2/cmsis2.h>

/* ------------------------------------------------------------------ */
/* time helpers                                                        */
/* ------------------------------------------------------------------ */

static uint64_t
now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void
ms_to_abstime(uint32_t ms, struct timespec *ts)
{
	clock_gettime(CLOCK_REALTIME, ts);
	ts->tv_sec += (time_t)(ms / 1000u);
	ts->tv_nsec += (long)(ms % 1000u) * 1000000L;
	if (ts->tv_nsec >= 1000000000L) {
		ts->tv_sec++;
		ts->tv_nsec -= 1000000000L;
	}
}

/* ------------------------------------------------------------------ */
/* threads                                                             */
/* ------------------------------------------------------------------ */

struct os_thread {
	pthread_t		tid;
	osThreadFunc_t		func;
	void			*arg;
	char			name[32];
	osPriority_t		priority;
	volatile osThreadState_t state;
};

static _Thread_local struct os_thread *tls_thread;
static struct os_thread main_thread = {
	.name = "main",
	.state = osThreadRunning,
	.priority = osPriorityNormal,
};

static void *
thread_trampoline(void *p)
{
	struct os_thread *t = p;

	tls_thread = t;
	t->state = osThreadRunning;
	t->func(t->arg);
	t->state = osThreadTerminated;
	return NULL;
}

osStatus_t
osKernelInitialize(void)
{
	return osOK;
}

osStatus_t
osKernelGetState(void)
{
	return osOK;
}

uint32_t
osKernelGetTickCount(void)
{
	return (uint32_t)now_ms();
}

osStatus_t
osDelay(uint32_t ticks)
{
	struct timespec ts;

	if (ticks == 0)
		ticks = 1;
	ts.tv_sec = ticks / 1000u;
	ts.tv_nsec = (long)(ticks % 1000u) * 1000000L;
	while (nanosleep(&ts, &ts) == -1 && errno == EINTR)
		;
	return osOK;
}

osThreadId_t
osThreadNew(osThreadFunc_t func, void *argument, const osThreadAttr_t *attr)
{
	struct os_thread *t;

	if (func == NULL)
		return NULL;
	t = calloc(1, sizeof(*t));
	if (t == NULL)
		return NULL;
	t->func = func;
	t->arg = argument;
	t->priority = attr != NULL ? attr->priority : osPriorityNormal;
	t->state = osThreadReady;
	if (attr != NULL && attr->name != NULL) {
		strncpy(t->name, attr->name, sizeof(t->name) - 1);
	} else {
		snprintf(t->name, sizeof(t->name), "uwifi-%p", (void *)t);
	}
	if (pthread_create(&t->tid, NULL, thread_trampoline, t) != 0) {
		free(t);
		return NULL;
	}
	return t;
}

osThreadId_t
osThreadGetId(void)
{
	return tls_thread != NULL ? tls_thread : &main_thread;
}

const char *
osThreadGetName(osThreadId_t thread_id)
{
	if (thread_id == NULL)
		return NULL;
	return thread_id->name;
}

osThreadState_t
osThreadGetState(osThreadId_t thread_id)
{
	if (thread_id == NULL)
		return osThreadInactive;
	return thread_id->state;
}

osStatus_t
osThreadSetPriority(osThreadId_t thread_id, osPriority_t priority)
{
	struct sched_param param;
	int policy;

	if (thread_id == NULL)
		return osErrorParameter;
	thread_id->priority = priority;
	if (pthread_getschedparam(thread_id->tid, &policy, &param) != 0)
		return osError;
	switch (priority) {
	case osPriorityIdle:
	case osPriorityLow:
		param.sched_priority = sched_get_priority_min(policy);
		break;
	case osPriorityHigh:
	case osPriorityRealtime:
		param.sched_priority = sched_get_priority_max(policy);
		break;
	default:
		param.sched_priority = 0;
		break;
	}
	if (pthread_setschedparam(thread_id->tid, policy, &param) != 0)
		return osError;
	return osOK;
}

osStatus_t
osThreadYield(void)
{
	sched_yield();
	return osOK;
}

osStatus_t
osThreadTerminate(osThreadId_t thread_id)
{
	if (thread_id == NULL)
		return osErrorParameter;
	if (thread_id == tls_thread) {
		thread_id->state = osThreadTerminated;
		pthread_exit(NULL);
	}
	pthread_cancel(thread_id->tid);
	pthread_join(thread_id->tid, NULL);
	thread_id->state = osThreadTerminated;
	return osOK;
}

/* ------------------------------------------------------------------ */
/* mutexes                                                             */
/* ------------------------------------------------------------------ */

struct os_mutex {
	pthread_mutex_t	lock;
	pthread_t	owner;
	int		locked;
	int		recursive;
	char		name[32];
};

osMutexId_t
osMutexNew(const osMutexAttr_t *attr)
{
	struct os_mutex *m;
	pthread_mutexattr_t ma;

	m = calloc(1, sizeof(*m));
	if (m == NULL)
		return NULL;
	pthread_mutexattr_init(&ma);
	if (attr != NULL && (attr->attr_bits & osMutexRecursive) != 0) {
		m->recursive = 1;
		pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
	}
	pthread_mutex_init(&m->lock, &ma);
	pthread_mutexattr_destroy(&ma);
	if (attr != NULL && attr->name != NULL)
		strncpy(m->name, attr->name, sizeof(m->name) - 1);
	return m;
}

osStatus_t
osMutexAcquire(osMutexId_t mutex_id, uint32_t timeout)
{
	int rc;

	if (mutex_id == NULL)
		return osErrorParameter;
	if (timeout == osWaitForever) {
		rc = pthread_mutex_lock(&mutex_id->lock);
	} else {
		struct timespec ts;

		ms_to_abstime(timeout == 0 ? 1 : timeout, &ts);
		rc = pthread_mutex_timedlock(&mutex_id->lock, &ts);
	}
	if (rc == 0) {
		if (!mutex_id->recursive || !mutex_id->locked) {
			mutex_id->owner = pthread_self();
			mutex_id->locked = 1;
		}
		return osOK;
	}
	return (rc == ETIMEDOUT) ? osErrorTimeout : osError;
}

osStatus_t
osMutexRelease(osMutexId_t mutex_id)
{
	if (mutex_id == NULL)
		return osErrorParameter;
	mutex_id->locked = 0;
	pthread_mutex_unlock(&mutex_id->lock);
	return osOK;
}

osStatus_t
osMutexDelete(osMutexId_t mutex_id)
{
	if (mutex_id == NULL)
		return osErrorParameter;
	pthread_mutex_destroy(&mutex_id->lock);
	free(mutex_id);
	return osOK;
}

osThreadId_t
osMutexGetOwner(osMutexId_t mutex_id)
{
	if (mutex_id == NULL || !mutex_id->locked)
		return NULL;
	if (tls_thread != NULL && pthread_equal(tls_thread->tid,
	    mutex_id->owner))
		return tls_thread;
	return NULL;
}

/* ------------------------------------------------------------------ */
/* semaphores                                                          */
/* ------------------------------------------------------------------ */

struct os_semaphore {
	sem_t	sem;
	char	name[32];
};

osSemaphoreId_t
osSemaphoreNew(uint32_t max_count, uint32_t initial_count,
    const osSemaphoreAttr_t *attr)
{
	struct os_semaphore *s;

	(void)max_count;
	s = calloc(1, sizeof(*s));
	if (s == NULL)
		return NULL;
	if (sem_init(&s->sem, 0, initial_count) != 0) {
		free(s);
		return NULL;
	}
	if (attr != NULL && attr->name != NULL)
		strncpy(s->name, attr->name, sizeof(s->name) - 1);
	return s;
}

osStatus_t
osSemaphoreAcquire(osSemaphoreId_t semaphore_id, uint32_t timeout)
{
	int rc;

	if (semaphore_id == NULL)
		return osErrorParameter;
	if (timeout == osWaitForever) {
		while (sem_wait(&semaphore_id->sem) != 0 && errno == EINTR)
			;
		return osOK;
	}
	{
		struct timespec ts;

		ms_to_abstime(timeout == 0 ? 1 : timeout, &ts);
		rc = sem_timedwait(&semaphore_id->sem, &ts);
	}
	if (rc == 0)
		return osOK;
	return (errno == ETIMEDOUT) ? osErrorTimeout : osError;
}

osStatus_t
osSemaphoreRelease(osSemaphoreId_t semaphore_id)
{
	if (semaphore_id == NULL)
		return osErrorParameter;
	return sem_post(&semaphore_id->sem) == 0 ? osOK : osError;
}

osStatus_t
osSemaphoreDelete(osSemaphoreId_t semaphore_id)
{
	if (semaphore_id == NULL)
		return osErrorParameter;
	sem_destroy(&semaphore_id->sem);
	free(semaphore_id);
	return osOK;
}

/* ------------------------------------------------------------------ */
/* timers                                                              */
/* ------------------------------------------------------------------ */

#ifndef __OpenBSD__
struct os_timer {
	timer_t		timer;
	osTimerFunc_t	func;
	void		*arg;
	osTimerType_t	type;
	char		name[32];
};

static void
timer_trampoline(union sigval sv)
{
	struct os_timer *t = sv.sival_ptr;

	if (t != NULL && t->func != NULL)
		t->func(t->arg);
}

osTimerId_t
osTimerNew(osTimerFunc_t func, osTimerType_t type, void *argument,
    const osTimerAttr_t *attr)
{
	struct os_timer *t;
	struct sigevent sev;

	if (func == NULL)
		return NULL;
	t = calloc(1, sizeof(*t));
	if (t == NULL)
		return NULL;
	t->func = func;
	t->arg = argument;
	t->type = type;
	memset(&sev, 0, sizeof(sev));
	sev.sigev_notify = SIGEV_THREAD;
	sev.sigev_notify_function = timer_trampoline;
	sev.sigev_value.sival_ptr = t;
	if (attr != NULL && attr->name != NULL)
		strncpy(t->name, attr->name, sizeof(t->name) - 1);
	if (timer_create(CLOCK_MONOTONIC, &sev, &t->timer) != 0) {
		free(t);
		return NULL;
	}
	return t;
}

osStatus_t
osTimerStart(osTimerId_t timer_id, uint32_t ticks)
{
	struct itimerspec its;

	if (timer_id == NULL)
		return osErrorParameter;
	if (ticks == 0)
		ticks = 1;
	memset(&its, 0, sizeof(its));
	its.it_value.tv_sec = ticks / 1000u;
	its.it_value.tv_nsec = (long)(ticks % 1000u) * 1000000L;
	if (timer_id->type == osTimerPeriodic) {
		its.it_interval.tv_sec = its.it_value.tv_sec;
		its.it_interval.tv_nsec = its.it_value.tv_nsec;
	}
	return timer_settime(timer_id->timer, 0, &its, NULL) == 0 ?
	    osOK : osError;
}

osStatus_t
osTimerStop(osTimerId_t timer_id)
{
	struct itimerspec its;

	if (timer_id == NULL)
		return osErrorParameter;
	memset(&its, 0, sizeof(its));
	return timer_settime(timer_id->timer, 0, &its, NULL) == 0 ?
	    osOK : osError;
}

osStatus_t
osTimerDelete(osTimerId_t timer_id)
{
	if (timer_id == NULL)
		return osErrorParameter;
	timer_delete(timer_id->timer);
	free(timer_id);
	return osOK;
}

#endif /* !__OpenBSD__ */

/* ------------------------------------------------------------------ */
/* message queues                                                      */
/* ------------------------------------------------------------------ */

struct os_message_queue {
	pthread_mutex_t	lock;
	pthread_cond_t	cond;
	uint8_t		*buf;
	uint32_t	count;
	uint32_t	size;
	uint32_t	head;
	uint32_t	tail;
	uint32_t	used;
	char		name[32];
};

osMessageQueueId_t
osMessageQueueNew(uint32_t msg_count, uint32_t msg_size,
    const osMessageQueueAttr_t *attr)
{
	struct os_message_queue *q;

	if (msg_count == 0 || msg_size == 0)
		return NULL;
	q = calloc(1, sizeof(*q));
	if (q == NULL)
		return NULL;
	q->buf = calloc(msg_count, msg_size);
	if (q->buf == NULL) {
		free(q);
		return NULL;
	}
	q->count = msg_count;
	q->size = msg_size;
	pthread_mutex_init(&q->lock, NULL);
	pthread_cond_init(&q->cond, NULL);
	if (attr != NULL && attr->name != NULL)
		strncpy(q->name, attr->name, sizeof(q->name) - 1);
	return q;
}

osStatus_t
osMessageQueuePut(osMessageQueueId_t mq_id, const void *msg_ptr,
    uint8_t msg_prio, uint32_t timeout)
{
	struct os_message_queue *q = mq_id;
	struct timespec ts;
	int rc = 0;

	(void)msg_prio;
	if (q == NULL || msg_ptr == NULL)
		return osErrorParameter;
	ms_to_abstime(timeout == osWaitForever ? 0x7FFFFFFFu :
	    (timeout == 0 ? 1 : timeout), &ts);
	pthread_mutex_lock(&q->lock);
	while (q->used == q->count) {
		if (timeout == osWaitForever) {
			rc = pthread_cond_wait(&q->cond, &q->lock);
		} else {
			rc = pthread_cond_timedwait(&q->cond, &q->lock, &ts);
		}
		if (rc == ETIMEDOUT) {
			pthread_mutex_unlock(&q->lock);
			return osErrorTimeout;
		}
	}
	memcpy(q->buf + (size_t)q->tail * q->size, msg_ptr, q->size);
	q->tail = (q->tail + 1) % q->count;
	q->used++;
	pthread_cond_signal(&q->cond);
	pthread_mutex_unlock(&q->lock);
	return osOK;
}

osStatus_t
osMessageQueueGet(osMessageQueueId_t mq_id, void *msg_ptr, uint8_t *msg_prio,
    uint32_t timeout)
{
	struct os_message_queue *q = mq_id;
	struct timespec ts;
	int rc = 0;

	(void)msg_prio;
	if (q == NULL || msg_ptr == NULL)
		return osErrorParameter;
	ms_to_abstime(timeout == osWaitForever ? 0x7FFFFFFFu :
	    (timeout == 0 ? 1 : timeout), &ts);
	pthread_mutex_lock(&q->lock);
	while (q->used == 0) {
		if (timeout == osWaitForever) {
			rc = pthread_cond_wait(&q->cond, &q->lock);
		} else {
			rc = pthread_cond_timedwait(&q->cond, &q->lock, &ts);
		}
		if (rc == ETIMEDOUT) {
			pthread_mutex_unlock(&q->lock);
			return osErrorTimeout;
		}
	}
	memcpy(msg_ptr, q->buf + (size_t)q->head * q->size, q->size);
	q->head = (q->head + 1) % q->count;
	q->used--;
	pthread_cond_signal(&q->cond);
	pthread_mutex_unlock(&q->lock);
	return osOK;
}

uint32_t
osMessageQueueGetCount(osMessageQueueId_t mq_id)
{
	struct os_message_queue *q = mq_id;
	uint32_t used;

	if (q == NULL)
		return 0;
	pthread_mutex_lock(&q->lock);
	used = q->used;
	pthread_mutex_unlock(&q->lock);
	return used;
}

osStatus_t
osMessageQueueDelete(osMessageQueueId_t mq_id)
{
	struct os_message_queue *q = mq_id;

	if (q == NULL)
		return osErrorParameter;
	pthread_cond_destroy(&q->cond);
	pthread_mutex_destroy(&q->lock);
	free(q->buf);
	free(q);
	return osOK;
}

/* ------------------------------------------------------------------ */
/* project extensions                                                  */
/* ------------------------------------------------------------------ */

static pthread_mutex_t critical_lock;
static pthread_once_t critical_once = PTHREAD_ONCE_INIT;

static void
critical_init(void)
{
	pthread_mutexattr_t ma;

	pthread_mutexattr_init(&ma);
	pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
	pthread_mutex_init(&critical_lock, &ma);
	pthread_mutexattr_destroy(&ma);
}

os_critical_state_t
osCriticalEnter(void)
{
	pthread_once(&critical_once, critical_init);
	pthread_mutex_lock(&critical_lock);
	return 0;
}

void
osCriticalExit(os_critical_state_t state)
{
	(void)state;
	pthread_mutex_unlock(&critical_lock);
}

void *
osMemoryAlloc(size_t size)
{
	return malloc(size);
}

void
osMemoryFree(void *ptr)
{
	free(ptr);
}
