/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * libusb backend for the imported LinuxKPI USB engine.
 *
 * The engine is the adapter-neutral URB core (linuxkpi_usb.c); this file is
 * one adapter.  It maps the seam's three operations onto libusb, and it also
 * constructs the minimal Linux USB device/interface/endpoint objects the
 * rtw88 probe expects from a host controller.
 *
 * The device objects are built from libusb's descriptors, not from a kernel
 * hub: the single adapter is opened by VID/PID, the WiFi interface (the one
 * with the bulk IN/OUT pair) is claimed, and the endpoints are registered with
 * the engine's hub-port object.
 */
#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <libusb-1.0/libusb.h>

#include <linux/usb.h>

#include "lkpi_usb_backend.h"
#include "linuxkpi_usb.h"

static uint64_t
now_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

/* usleep() is not declared under strict POSIX on FreeBSD; the backend only
 * needs millisecond sleeps. */
static void
uwifi_sleep_ms(unsigned int ms)
{
	struct timespec ts;

	ts.tv_sec = ms / 1000u;
	ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
	(void)nanosleep(&ts, NULL);
}

/* ------------------------------------------------------------------ */
/* objects handed to the engine                                        */
/* ------------------------------------------------------------------ */

#define UWIFI_MAX_EPS	8

struct uwifi_libusb;
#ifdef __OpenBSD__
struct uwifi_libusb_worker;
#endif

struct uwifi_libusb_ep {
	uint8_t		addr;	/* bEndpointAddress, 0 for ep0 */
	uint8_t		type;	/* USB_ENDPOINT_XFER_* */
	uint8_t		maxp_hi;	/* high-bandwidth companion, unused */
#ifdef __OpenBSD__
	struct uwifi_libusb_worker *worker;	/* async lane, see below */
#endif
};

struct uwifi_libusb_dev {
	libusb_context		*libusb;
	libusb_device_handle	*handle;
	uint8_t			interface;
	uint8_t			config_value;
	uint16_t		vid;
	uint16_t		pid;
};

#ifdef __OpenBSD__
/*
 * OpenBSD transport lane.
 *
 * libusb 1.0.30's OpenBSD backend is the "Synchronous OpenBSD backend": it
 * opens the ugen(4) endpoint node and performs read(2)/write(2) inside
 * libusb_submit_transfer(), then signals the completion for the event thread
 * afterwards; libusb_cancel_transfer() returns LIBUSB_ERROR_NOT_SUPPORTED
 * and a transfer with timeout 0 waits forever.  The engine submits RX URBs
 * with timeout 0 and expects a non-blocking submit, so every non-control
 * endpoint gets one worker thread with its own URB FIFO: submit only
 * enqueues, the worker runs one transfer at a time, and the event thread
 * stays the only libusb event pump.
 *
 * The engine still keeps one URB in flight per endpoint, but its drain thread
 * arms the next URB before running the driver completion callback, so two
 * backend items can briefly overlap (the completion of item N and the submit
 * of item N+1); the FIFO covers that.
 */
#define UWIFI_OBSD_IN_TIMEOUT_MS	200	/* bulk/interrupt IN poll slice */
#define UWIFI_OBSD_OUT_TIMEOUT_MS	1000	/* one-shot bulk/interrupt OUT */
#define UWIFI_OBSD_CTRL_TIMEOUT_MS	5000	/* control transfer */
#define UWIFI_OBSD_CB_GRACE_MS		2000	/* event-thread callback margin */
#define UWIFI_OBSD_KILL_WAIT_MS		(UWIFI_OBSD_OUT_TIMEOUT_MS + 3000)

/* one queued URB of an endpoint worker; refcounted because a kill may still
 * be waiting on it after the worker delivered the completion */
struct uwifi_libusb_qitem {
	struct uwifi_libusb_qitem *next;
	struct lkpi_usb_be_urb	*be;
	void			*buf;	/* transfer_buffer snapshot */
	uint32_t		len;
	uint8_t			addr;
	uint8_t			type;
	int			refs;	/* worker + kill waiters */
	int			cancelled;	/* kill requested */
	int			retired;	/* completion delivered */
};

struct uwifi_libusb_worker {
	struct uwifi_libusb		*usb;
	struct uwifi_libusb_ep		*ep;
	pthread_t			thread;
	pthread_mutex_t			lock;
	pthread_cond_t			cond;
	struct uwifi_libusb_qitem	*head;
	struct uwifi_libusb_qitem	*tail;
	struct uwifi_libusb_qitem	*cur;	/* in flight */
	int				started;
	int				stop;
	uint64_t			submit_n;
	uint64_t			complete_n;
	uint64_t			retry_n;
	uint64_t			kill_n;
	/* Transport timing, printed under UWIFI_USB_STATS=1: the inline
	 * transfer time (libusb_submit_transfer -> ugen read/write) and the
	 * completion-delivery time (submit returned -> event-thread callback
	 * landed on the worker's semaphore).  They separate "the USB transfer
	 * itself is slow" from "the completion delivery is slow". */
	uint64_t			stat_bytes;
	uint64_t			stat_xfer_us_sum;
	uint64_t			stat_xfer_us_max;
	uint64_t			stat_wait_us_sum;
	uint64_t			stat_wait_us_max;
	uint64_t			stat_reported;
};
#endif /* __OpenBSD__ */

struct uwifi_libusb {
	struct uwifi_libusb_dev	dev;
	struct lkpi_usb_be_hubport hport;
	struct lkpi_usb_be_ep	ep0;
	struct uwifi_libusb_ep	ep0_ctx;
	struct lkpi_usb_be_ep	eps[UWIFI_MAX_EPS];
	struct uwifi_libusb_ep	ep_ctx[UWIFI_MAX_EPS];

	struct usb_device	udev;
	struct usb_interface	intf;
	struct usb_host_interface alt;
	struct usb_host_endpoint heps[UWIFI_MAX_EPS];
	struct usb_host_config	config;

	pthread_t		event_thread;
	int			event_thread_started;
	volatile int		stop;
	int			debug;
	int			usb_stats;	/* UWIFI_USB_STATS=1 */
	/* Bring-up diagnostics: submit/completion/event-loop counters.  They
	 * are printed only when a synchronous transfer times out, which is
	 * the failure shape behind the -110 register-read reports. */
	uint64_t		stat_submits;
	uint64_t		stat_done;
	uint64_t		stat_timeout;
	uint64_t		stat_cancelled;
	uint64_t		last_done_us;
	uint64_t		evt_loops;
	uint64_t		evt_errors;
	uint64_t		last_loop_us;
	int			last_evt_rc;
	int			last_evt_errno;
#ifdef __OpenBSD__
	struct uwifi_libusb_worker workers[UWIFI_MAX_EPS];
	uint64_t		stat_abandoned;
#endif
};

static struct uwifi_libusb *g_uwifi_usb;

/* defined after uwifi_libusb_open(); the OpenBSD worker-start failure path
 * tears the half-open handle down through the normal close sequence */
void	uwifi_libusb_close(struct uwifi_libusb *usb);

/* ------------------------------------------------------------------ */
/* error mapping                                                       */
/* ------------------------------------------------------------------ */

static int
map_libusb_error(int rc)
{
	switch (rc) {
	case LIBUSB_SUCCESS:
		return 0;
	case LIBUSB_ERROR_NO_MEM:
		return -LKPI_USB_BE_ERR_NOMEM;
	case LIBUSB_ERROR_INVALID_PARAM:
		return -LKPI_USB_BE_ERR_INVAL;
	case LIBUSB_ERROR_NO_DEVICE:
	case LIBUSB_ERROR_NOT_FOUND:
		return -LKPI_USB_BE_ERR_NODEV;
	case LIBUSB_ERROR_NOT_SUPPORTED:
		return -LKPI_USB_BE_ERR_NOTSUPP;
	case LIBUSB_ERROR_BUSY:
		return -LKPI_USB_BE_ERR_BUSY;
	case LIBUSB_ERROR_TIMEOUT:
		return -LKPI_USB_BE_ERR_TIMEOUT;
	case LIBUSB_ERROR_PIPE:
	case LIBUSB_ERROR_OVERFLOW:
		return -LKPI_USB_BE_ERR_STALL;
	case LIBUSB_ERROR_NO_MEM + 1000:
		return -LKPI_USB_BE_ERR_NOMEM;
	case LIBUSB_ERROR_IO:
	case LIBUSB_ERROR_INTERRUPTED:
	case LIBUSB_ERROR_OTHER:
	default:
		return -LKPI_USB_BE_ERR_IO;
	}
}

static int
map_transfer_status(enum libusb_transfer_status st)
{
	switch (st) {
	case LIBUSB_TRANSFER_COMPLETED:
		return 0;
	case LIBUSB_TRANSFER_TIMED_OUT:
		return -LKPI_USB_BE_ERR_TIMEOUT;
	case LIBUSB_TRANSFER_CANCELLED:
		return -LKPI_USB_BE_ERR_CANCELLED;
	case LIBUSB_TRANSFER_STALL:
	case LIBUSB_TRANSFER_OVERFLOW:
		return -LKPI_USB_BE_ERR_STALL;
	case LIBUSB_TRANSFER_NO_DEVICE:
		return -LKPI_USB_BE_ERR_NODEV;
	case LIBUSB_TRANSFER_ERROR:
	default:
		return -LKPI_USB_BE_ERR_IO;
	}
}

/* ------------------------------------------------------------------ */
/* asynchronous transfers                                              */
/* ------------------------------------------------------------------ */

#ifndef __OpenBSD__
/* The asynchronous lane of the non-OpenBSD backends completes directly from
 * the libusb event thread; OpenBSD queues URBs for an endpoint worker and
 * uses the wait record below instead. */
struct uwifi_libusb_xfer {
	struct lkpi_usb_be_urb	*be;
	struct libusb_transfer	*xfer;
	struct uwifi_libusb	*usb;
};

static void LIBUSB_CALL
xfer_complete(struct libusb_transfer *xfer)
{
	struct uwifi_libusb_xfer *x = xfer->user_data;
	struct lkpi_usb_be_urb *be = x->be;
	int nbytes = (int)xfer->actual_length;

	if (g_uwifi_usb != NULL) {
		g_uwifi_usb->stat_done++;
		g_uwifi_usb->last_done_us = now_us();
	}
	if (be != NULL) {
		be->actual_length = xfer->actual_length;
		be->errorcode = map_transfer_status(xfer->status);
		be->hcpriv = NULL;
		if (be->complete != NULL)
			be->complete(be->arg, nbytes);
	}
	libusb_free_transfer(xfer);
	free(x);
}
#endif /* !__OpenBSD__ */

/* ------------------------------------------------------------------ */
/* the seam                                                            */
/* ------------------------------------------------------------------ */

/*
 * The FreeBSD base libusb's synchronous helpers (libusb_control_transfer et
 * al.) run their own internal event pump; with the backend's dedicated event
 * thread also pumping the same context, control transfers never completed on
 * FreeBSD (register reads returned -110; later a hard hang).  Every sync
 * transfer now goes through the event thread: submit asynchronously and wait
 * on a semaphore for the callback.  The libusb API is thread-safe; the event
 * thread is the only event pump.
 *
 * Not built on OpenBSD: its synchronous backend performs the transfer inside
 * libusb_submit_transfer() and the OpenBSD lane below has its own wait shape.
 */
#ifndef __OpenBSD__
struct uwifi_sync_wait {
	sem_t	sem;
	int	status;		/* libusb_transfer_status */
	int	actual;
	int	done;
};

static void LIBUSB_CALL
sync_xfer_complete(struct libusb_transfer *xfer)
{
	struct uwifi_sync_wait *w = xfer->user_data;

	if (g_uwifi_usb != NULL) {
		g_uwifi_usb->stat_done++;
		g_uwifi_usb->last_done_us = now_us();
	}
	if (w != NULL) {
		w->status = xfer->status;
		w->actual = (int)xfer->actual_length;
		w->done = 1;
		sem_post(&w->sem);
	}
}

/*
 * One line per timed-out transfer: the counters separate "the event thread
 * is not getting completions from the stack" (done/submits flat while
 * evt_loops advances) from "the event thread itself is stuck" (evt_loops and
 * last_loop_age frozen).
 */
static void
uwifi_libusb_log_timeout(struct uwifi_libusb *usb, struct libusb_transfer *xfer,
    int timeout_ms)
{
	uint64_t now = now_us();
	long long done_age = -1, loop_age = -1;

	if (usb == NULL)
		return;
	if (usb->last_done_us != 0)
		done_age = (long long)((now - usb->last_done_us) / 1000);
	if (usb->last_loop_us != 0)
		loop_age = (long long)((now - usb->last_loop_us) / 1000);
	fprintf(stderr, "[usb] xfer timeout type=%s timeout_ms=%d submits=%llu "
	    "done=%llu timeouts=%llu cancels=%llu evt_loops=%llu "
	    "evt_errors=%llu last_done_age_ms=%lld last_loop_age_ms=%lld "
	    "evt_rc=%d evt_errno=%d\n",
	    xfer->type == LIBUSB_TRANSFER_TYPE_CONTROL ? "control" :
	    xfer->type == LIBUSB_TRANSFER_TYPE_BULK ? "bulk" :
	    xfer->type == LIBUSB_TRANSFER_TYPE_INTERRUPT ? "interrupt" :
	    "other",
	    timeout_ms, (unsigned long long)usb->stat_submits,
	    (unsigned long long)usb->stat_done,
	    (unsigned long long)usb->stat_timeout,
	    (unsigned long long)usb->stat_cancelled,
	    (unsigned long long)usb->evt_loops,
	    (unsigned long long)usb->evt_errors, done_age, loop_age,
	    usb->last_evt_rc, usb->last_evt_errno);
}

static int
uwifi_libusb_sync_xfer(struct uwifi_libusb *usb, struct libusb_transfer *xfer,
    int timeout_ms, int *actual_out)
{
	struct uwifi_sync_wait w;
	struct timespec ts;
	int rc;

	memset(&w, 0, sizeof(w));
	if (sem_init(&w.sem, 0, 0) != 0)
		return -LKPI_USB_BE_ERR_NOMEM;
	xfer->user_data = &w;
	usb->stat_submits++;
	rc = libusb_submit_transfer(xfer);
	if (rc != 0) {
		sem_destroy(&w.sem);
		return map_libusb_error(rc);
	}
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += (time_t)((timeout_ms + 1000) / 1000);
	if (sem_timedwait(&w.sem, &ts) != 0) {
		usb->stat_timeout++;
		/* cancel and give the callback a moment to run before the
		 * transfer (and this stack frame) goes away */
		(void)libusb_cancel_transfer(xfer);
		usb->stat_cancelled++;
		clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_sec += 2;
		(void)sem_timedwait(&w.sem, &ts);
	}
	if (!w.done || w.status == LIBUSB_TRANSFER_TIMED_OUT)
		uwifi_libusb_log_timeout(usb, xfer, timeout_ms);
	sem_destroy(&w.sem);
	if (actual_out != NULL)
		*actual_out = w.actual;
	if (!w.done)
		return -LKPI_USB_BE_ERR_TIMEOUT;
	switch (w.status) {
	case LIBUSB_TRANSFER_COMPLETED:
		return 0;
	case LIBUSB_TRANSFER_TIMED_OUT:
		return -LKPI_USB_BE_ERR_TIMEOUT;
	case LIBUSB_TRANSFER_CANCELLED:
		return -LKPI_USB_BE_ERR_TIMEOUT;
	case LIBUSB_TRANSFER_STALL:
		return -LKPI_USB_BE_ERR_STALL;
	case LIBUSB_TRANSFER_NO_DEVICE:
		return -LKPI_USB_BE_ERR_NODEV;
	case LIBUSB_TRANSFER_OVERFLOW:
		return -LKPI_USB_BE_ERR_STALL;
	default:
		return -LKPI_USB_BE_ERR_IO;
	}
}
#endif /* !__OpenBSD__ */

#ifdef __OpenBSD__
/* ------------------------------------------------------------------ */
/* OpenBSD synchronous-backend transport                               */
/* ------------------------------------------------------------------ */

/* one wait record per transfer that libusb_submit_transfer() performed
 * inline; the event thread runs the completion callback later.  It is
 * heap-allocated because an abandoned wait must survive as a leak instead of
 * leaving a late callback a dead stack frame to write into. */
struct uwifi_obsd_wait {
	sem_t	sem;
	int	status;		/* libusb_transfer_status */
	int	actual;		/* actual_length */
};

static void LIBUSB_CALL
uwifi_obsd_wait_complete(struct libusb_transfer *xfer)
{
	struct uwifi_obsd_wait *w = xfer->user_data;

	if (g_uwifi_usb != NULL) {
		g_uwifi_usb->stat_done++;
		g_uwifi_usb->last_done_us = now_us();
	}
	if (w == NULL)
		return;
	w->status = xfer->status;
	w->actual = (int)xfer->actual_length;
	sem_post(&w->sem);
}

/*
 * Submit one transfer and wait for the event thread to deliver its completion.
 *
 * The synchronous OpenBSD backend runs the transfer inside
 * libusb_submit_transfer(): a return of 0 means "done, completion queued for
 * the event thread"; any error return means no completion will ever be
 * queued (notably LIBUSB_ERROR_TIMEOUT - do not wait on the semaphore then).
 *
 * A wait timeout means the event thread is not consuming completions.  The
 * transfer and this wait record stay owned by libusb and the late callback:
 * they are leaked deliberately (logged once) and *leaked is set, so the
 * caller keeps its hands off both.
 */
static int
uwifi_obsd_submit_wait(struct uwifi_libusb *usb, struct libusb_transfer *xfer,
    int timeout_ms, int *status_out, int *actual_out, bool *leaked,
    uint64_t *xfer_us_out, uint64_t *wait_us_out)
{
	struct uwifi_obsd_wait *w;
	struct timespec ts;
	uint64_t t0, t1;
	int rc;

	*leaked = false;
	*xfer_us_out = 0;
	*wait_us_out = 0;
	w = calloc(1, sizeof(*w));
	if (w == NULL)
		return -LKPI_USB_BE_ERR_NOMEM;
	if (sem_init(&w->sem, 0, 0) != 0) {
		free(w);
		return -LKPI_USB_BE_ERR_NOMEM;
	}
	xfer->user_data = w;
	t0 = now_us();
	rc = libusb_submit_transfer(xfer);
	t1 = now_us();
	if (rc != 0) {
		sem_destroy(&w->sem);
		free(w);
		return map_libusb_error(rc);
	}
	*xfer_us_out = t1 - t0;
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += (time_t)((timeout_ms + UWIFI_OBSD_CB_GRACE_MS + 999) /
	    1000);
	if (sem_timedwait(&w->sem, &ts) != 0) {
		if (usb != NULL) {
			usb->stat_abandoned++;
			if (usb->stat_abandoned == 1)
				fprintf(stderr, "[usb] openbsd: completion "
				    "wait abandoned (event thread stalled); "
				    "leaking the transfer\n");
		}
		*leaked = true;
		return -LKPI_USB_BE_ERR_TIMEOUT;
	}
	*wait_us_out = now_us() - t1;
	*status_out = w->status;
	*actual_out = w->actual;
	sem_destroy(&w->sem);
	free(w);
	return 0;
}

/* ------------------------------------------------------------------ */
/* per-endpoint URB worker                                             */
/* ------------------------------------------------------------------ */

static void
uwifi_obsd_qput(struct uwifi_libusb_worker *w, struct uwifi_libusb_qitem *q)
{
	bool freeit = false;

	pthread_mutex_lock(&w->lock);
	if (--q->refs == 0)
		freeit = true;
	pthread_mutex_unlock(&w->lock);
	if (freeit)
		free(q);
}

/*
 * Deliver the one completion the engine is owed for this queue item and drop
 * the worker's reference.  be->hcpriv is cleared under the worker lock before
 * the engine callback runs, so a concurrent kill either owns the item (and
 * sees the retire flag) or finds nothing to cancel.  The completion runs
 * before q->retired is published: a kill waiter only returns once the engine
 * itself has the completion, so its kill-quiesce loop sees DONE instead of
 * re-killing an urb that is still marked INFLIGHT.  After be->complete() this
 * item must not touch be again: the engine may have re-armed and refilled the
 * same backend urb while the completion was being delivered.
 */
static void
uwifi_obsd_qretire(struct uwifi_libusb_worker *w, struct uwifi_libusb_qitem *q,
    uint32_t actual, int err)
{
	struct lkpi_usb_be_urb *be = q->be;

	pthread_mutex_lock(&w->lock);
	w->cur = NULL;
	be->actual_length = actual;
	be->errorcode = err;
	be->hcpriv = NULL;
	pthread_mutex_unlock(&w->lock);

	w->complete_n++;
	if (w->usb->debug)
		fprintf(stderr, "[usb] openbsd: ep 0x%02x complete actual=%u "
		    "err=%d cancelled=%d\n", q->addr, actual, err,
		    q->cancelled);
	if (be->complete != NULL)
		be->complete(be->arg, err == 0 ? (int)actual : 0);

	pthread_mutex_lock(&w->lock);
	q->retired = 1;
	pthread_cond_broadcast(&w->cond);
	pthread_mutex_unlock(&w->lock);
	uwifi_obsd_qput(w, q);
}

/*
 * 0 = run the transfer, 1 = the URB was cancelled, 2 = the worker is
 * shutting down (a queued or in-flight URB is completed with the error).
 */
static int
uwifi_obsd_stop_state(struct uwifi_libusb_worker *w,
    struct uwifi_libusb_qitem *q, int *err_out)
{
	int state = 0;

	pthread_mutex_lock(&w->lock);
	if (w->stop) {
		state = 2;
		*err_out = -LKPI_USB_BE_ERR_SHUTDOWN;
	} else if (q->cancelled) {
		state = 1;
		*err_out = -LKPI_USB_BE_ERR_CANCELLED;
	}
	pthread_mutex_unlock(&w->lock);
	return state;
}

/*
 * Transport-timing counters, printed in blocks of 512 completions when
 * UWIFI_USB_STATS=1.  Each line carries deltas since the previous line, so
 * one run can be compared window by window without restarting the daemon.
 * The two durations split the per-transfer cost into the inline ugen
 * read/write (xfer) and the event-thread completion delivery (wait).
 */
static void
uwifi_obsd_stats_add(struct uwifi_libusb_worker *w, uint64_t bytes,
    uint64_t xfer_us, uint64_t wait_us)
{
	uint64_t n;

	w->stat_bytes += bytes;
	w->stat_xfer_us_sum += xfer_us;
	if (xfer_us > w->stat_xfer_us_max)
		w->stat_xfer_us_max = xfer_us;
	w->stat_wait_us_sum += wait_us;
	if (wait_us > w->stat_wait_us_max)
		w->stat_wait_us_max = wait_us;
	if (!w->usb->usb_stats)
		return;
	n = ++w->stat_reported;
	if (n < 512)
		return;
	fprintf(stderr, "usb-stats: ep=0x%02x %s n=%llu bytes=%llu "
	    "xfer_us_avg=%llu xfer_us_max=%llu wait_us_avg=%llu "
	    "wait_us_max=%llu\n",
	    w->ep != NULL ? w->ep->addr : 0,
	    (w->ep != NULL &&
	    (w->ep->addr & LIBUSB_ENDPOINT_DIR_MASK) != 0) ? "in" : "out",
	    (unsigned long long)n,
	    (unsigned long long)w->stat_bytes,
	    (unsigned long long)(w->stat_xfer_us_sum / n),
	    (unsigned long long)w->stat_xfer_us_max,
	    (unsigned long long)(w->stat_wait_us_sum / n),
	    (unsigned long long)w->stat_wait_us_max);
	w->stat_bytes = 0;
	w->stat_xfer_us_sum = 0;
	w->stat_xfer_us_max = 0;
	w->stat_wait_us_sum = 0;
	w->stat_wait_us_max = 0;
	w->stat_reported = 0;
}

/*
 * Bulk/interrupt IN: poll with a finite timeout and do not complete the URB
 * until a report arrives (an RX URB is armed once and waits for the device).
 * A timed-out read is reported by libusb_submit_transfer() itself, with no
 * completion queued; a short read is a successful completion carrying the
 * bytes.
 *
 * O2 risk: ugen(4) reads at most 1024 bytes per USB transfer and stops its
 * read loop on the first short packet (sys/dev/usb/ugen.c, UGEN_BBSIZE).  A
 * report whose length is an exact multiple of 1024 makes ugen wait for the
 * next packet (up to the timeout); if none arrives the whole read fails and
 * the bytes already buffered in that call are lost.  This first version does
 * not chunk the URB into 1024-byte reads, because a chunk boundary would also
 * split a larger aggregated report; a descriptor-aware or chunked variant may
 * replace it if O2 shows exact-1024-multiple reports on the wire.
 */
static int
uwifi_obsd_worker_in(struct uwifi_libusb_worker *w,
    struct uwifi_libusb_qitem *q, uint32_t *len_out)
{
	struct uwifi_libusb *usb = w->usb;
	struct libusb_transfer *xfer;
	int rc, status, actual, state, err;
	bool leaked;
	uint64_t xfer_us, wait_us;

	if (q->len == 0) {
		*len_out = 0;
		return 0;
	}
	for (;;) {
		state = uwifi_obsd_stop_state(w, q, &err);
		if (state != 0)
			return err;
		xfer = libusb_alloc_transfer(0);
		if (xfer == NULL)
			return -LKPI_USB_BE_ERR_NOMEM;
		if (q->type == USB_ENDPOINT_XFER_INT) {
			libusb_fill_interrupt_transfer(xfer, usb->dev.handle,
			    q->addr, q->buf, (int)q->len,
			    uwifi_obsd_wait_complete, NULL,
			    UWIFI_OBSD_IN_TIMEOUT_MS);
		} else {
			libusb_fill_bulk_transfer(xfer, usb->dev.handle,
			    q->addr, q->buf, (int)q->len,
			    uwifi_obsd_wait_complete, NULL,
			    UWIFI_OBSD_IN_TIMEOUT_MS);
		}
		w->submit_n++;
		status = LIBUSB_TRANSFER_COMPLETED;
		actual = 0;
		leaked = false;
		xfer_us = 0;
		wait_us = 0;
		rc = uwifi_obsd_submit_wait(usb, xfer, UWIFI_OBSD_IN_TIMEOUT_MS,
		    &status, &actual, &leaked, &xfer_us, &wait_us);
		if (rc != 0) {
			if (!leaked)
				libusb_free_transfer(xfer);
			if (leaked)
				return -LKPI_USB_BE_ERR_TIMEOUT;
			if (rc == -LKPI_USB_BE_ERR_TIMEOUT) {
				/* no data this round: not an URB outcome,
				 * keep waiting for the device */
				w->retry_n++;
				continue;
			}
			return rc;
		}
		libusb_free_transfer(xfer);
		if (status == LIBUSB_TRANSFER_COMPLETED && actual > 0) {
			uwifi_obsd_stats_add(w, (uint64_t)actual, xfer_us,
			    wait_us);
			*len_out = (uint32_t)actual;
			return 0;
		}
		if (status == LIBUSB_TRANSFER_COMPLETED) {
			/* zero-length completion (interrupt poll timeout or
			 * a zero-length packet) carries no RX report */
			w->retry_n++;
			continue;
		}
		return map_transfer_status(
		    (enum libusb_transfer_status)status);
	}
}

/*
 * Bulk/interrupt OUT: one submit with a finite timeout, then complete the URB
 * on success, timeout or error - a timed-out OUT has an unknown device-side
 * state, so it must not be retried here.  URB_ZERO_PACKET is not forwarded:
 * the OpenBSD backend refuses LIBUSB_TRANSFER_ADD_ZERO_PACKET, and a bulk
 * write to ugen runs to completion as a byte stream.
 */
static int
uwifi_obsd_worker_out(struct uwifi_libusb_worker *w,
    struct uwifi_libusb_qitem *q, uint32_t *len_out)
{
	struct uwifi_libusb *usb = w->usb;
	struct libusb_transfer *xfer;
	int rc, status, actual, state, err;
	bool leaked = false;
	uint64_t xfer_us = 0, wait_us = 0;

	*len_out = 0;
	state = uwifi_obsd_stop_state(w, q, &err);
	if (state != 0)
		return err;
	if (q->len == 0)
		return 0;
	xfer = libusb_alloc_transfer(0);
	if (xfer == NULL)
		return -LKPI_USB_BE_ERR_NOMEM;
	if (q->type == USB_ENDPOINT_XFER_INT) {
		libusb_fill_interrupt_transfer(xfer, usb->dev.handle, q->addr,
		    q->buf, (int)q->len, uwifi_obsd_wait_complete, NULL,
		    UWIFI_OBSD_OUT_TIMEOUT_MS);
	} else {
		libusb_fill_bulk_transfer(xfer, usb->dev.handle, q->addr,
		    q->buf, (int)q->len, uwifi_obsd_wait_complete, NULL,
		    UWIFI_OBSD_OUT_TIMEOUT_MS);
	}
	w->submit_n++;
	status = LIBUSB_TRANSFER_COMPLETED;
	actual = 0;
	rc = uwifi_obsd_submit_wait(usb, xfer, UWIFI_OBSD_OUT_TIMEOUT_MS,
	    &status, &actual, &leaked, &xfer_us, &wait_us);
	if (!leaked)
		libusb_free_transfer(xfer);
	if (rc != 0)
		return rc;
	if (status != LIBUSB_TRANSFER_COMPLETED)
		return map_transfer_status((enum libusb_transfer_status)status);
	uwifi_obsd_stats_add(w, (uint64_t)actual, xfer_us, wait_us);
	*len_out = (uint32_t)actual;
	return 0;
}

static void *
uwifi_obsd_worker_thread(void *arg)
{
	struct uwifi_libusb_worker *w = arg;
	struct uwifi_libusb_qitem *q;
	uint32_t actual;
	int err, state;

	for (;;) {
		pthread_mutex_lock(&w->lock);
		while (w->head == NULL && !w->stop)
			pthread_cond_wait(&w->cond, &w->lock);
		if (w->head == NULL && w->stop) {
			pthread_mutex_unlock(&w->lock);
			break;
		}
		q = w->head;
		w->head = q->next;
		if (w->head == NULL)
			w->tail = NULL;
		w->cur = q;
		pthread_mutex_unlock(&w->lock);

		state = uwifi_obsd_stop_state(w, q, &err);
		if (state != 0) {
			uwifi_obsd_qretire(w, q, 0, err);
			continue;
		}
		actual = 0;
		if ((q->addr & LIBUSB_ENDPOINT_DIR_MASK) ==
		    LIBUSB_ENDPOINT_IN) {
			err = uwifi_obsd_worker_in(w, q, &actual);
		} else if (q->type == USB_ENDPOINT_XFER_BULK ||
		    q->type == USB_ENDPOINT_XFER_INT) {
			err = uwifi_obsd_worker_out(w, q, &actual);
		} else {
			err = -LKPI_USB_BE_ERR_NOTSUPP;
		}
		uwifi_obsd_qretire(w, q, err == 0 ? actual : 0, err);
	}

	/* shutdown: URBs still queued get their one completion */
	for (;;) {
		pthread_mutex_lock(&w->lock);
		q = w->head;
		if (q != NULL) {
			w->head = q->next;
			if (w->head == NULL)
				w->tail = NULL;
			w->cur = q;
		}
		pthread_mutex_unlock(&w->lock);
		if (q == NULL)
			break;
		uwifi_obsd_qretire(w, q, 0, -LKPI_USB_BE_ERR_SHUTDOWN);
	}
	return NULL;
}

static int
uwifi_obsd_workers_start(struct uwifi_libusb *usb)
{
	int i;

	for (i = 0; i < UWIFI_MAX_EPS; i++) {
		struct uwifi_libusb_worker *w = &usb->workers[i];
		struct uwifi_libusb_ep *ep = &usb->ep_ctx[i];

		if (ep->addr == 0 ||
		    ep->type == USB_ENDPOINT_XFER_CONTROL)
			continue;
		memset(w, 0, sizeof(*w));
		w->usb = usb;
		w->ep = ep;
		if (pthread_mutex_init(&w->lock, NULL) != 0)
			return -LKPI_USB_BE_ERR_NOMEM;
		if (pthread_cond_init(&w->cond, NULL) != 0) {
			pthread_mutex_destroy(&w->lock);
			return -LKPI_USB_BE_ERR_NOMEM;
		}
		if (pthread_create(&w->thread, NULL,
		    uwifi_obsd_worker_thread, w) != 0) {
			pthread_cond_destroy(&w->cond);
			pthread_mutex_destroy(&w->lock);
			return -LKPI_USB_BE_ERR_NOMEM;
		}
		w->started = 1;
		ep->worker = w;
	}
	return 0;
}

/*
 * Stop and join every endpoint worker.  Called before the event thread stops:
 * an in-flight transfer is abandoned within one transfer timeout, its URB is
 * completed with SHUTDOWN (or CANCELLED), and the event thread is still there
 * to run the completion callbacks.  After this no worker touches usb.
 */
static void
uwifi_obsd_workers_stop(struct uwifi_libusb *usb)
{
	int i;

	for (i = 0; i < UWIFI_MAX_EPS; i++) {
		struct uwifi_libusb_worker *w = &usb->workers[i];

		if (!w->started)
			continue;
		pthread_mutex_lock(&w->lock);
		w->stop = 1;
		pthread_cond_broadcast(&w->cond);
		pthread_mutex_unlock(&w->lock);
	}
	for (i = 0; i < UWIFI_MAX_EPS; i++) {
		struct uwifi_libusb_worker *w = &usb->workers[i];

		if (!w->started)
			continue;
		pthread_join(w->thread, NULL);
		w->started = 0;
		if (w->ep != NULL)
			w->ep->worker = NULL;
		if (usb->debug || usb->usb_stats)
			fprintf(stderr, "[usb] openbsd: ep 0x%02x worker "
			    "submits=%llu completions=%llu retries=%llu "
			    "kills=%llu bytes=%llu xfer_us_sum=%llu "
			    "xfer_us_max=%llu wait_us_sum=%llu "
			    "wait_us_max=%llu\n",
			    w->ep != NULL ? w->ep->addr : 0,
			    (unsigned long long)w->submit_n,
			    (unsigned long long)w->complete_n,
			    (unsigned long long)w->retry_n,
			    (unsigned long long)w->kill_n,
			    (unsigned long long)w->stat_bytes,
			    (unsigned long long)w->stat_xfer_us_sum,
			    (unsigned long long)w->stat_xfer_us_max,
			    (unsigned long long)w->stat_wait_us_sum,
			    (unsigned long long)w->stat_wait_us_max);
		pthread_cond_destroy(&w->cond);
		pthread_mutex_destroy(&w->lock);
	}
}

/* ------------------------------------------------------------------ */
/* control transfers through the event thread                          */
/* ------------------------------------------------------------------ */

/*
 * The control transfer is synchronous in the engine.  Run it in the calling
 * thread (the synchronous backend performs it inline) and wait for the event
 * thread's completion callback; no libusb_control_transfer() helper is used,
 * so the event thread stays the only event pump.
 */
static int
uwifi_obsd_control_transfer(struct uwifi_libusb *usb,
    const struct lkpi_usb_setup_packet *setup, void *buffer)
{
	uint8_t *ctrl_buf;
	struct libusb_transfer *xfer;
	bool is_in, leaked = false;
	uint64_t t0 = now_us();
	uint64_t xfer_us = 0, wait_us = 0;
	int rc, status, actual;

	ctrl_buf = calloc(1, LIBUSB_CONTROL_SETUP_SIZE + setup->wLength);
	if (ctrl_buf == NULL)
		return -LKPI_USB_BE_ERR_NOMEM;
	libusb_fill_control_setup(ctrl_buf, setup->bmRequestType,
	    setup->bRequest, setup->wValue, setup->wIndex, setup->wLength);
	is_in = (setup->bmRequestType & 0x80) != 0;
	if (!is_in && setup->wLength != 0)
		memcpy(ctrl_buf + LIBUSB_CONTROL_SETUP_SIZE, buffer,
		    setup->wLength);
	xfer = libusb_alloc_transfer(0);
	if (xfer == NULL) {
		free(ctrl_buf);
		return -LKPI_USB_BE_ERR_NOMEM;
	}
	libusb_fill_control_transfer(xfer, usb->dev.handle, ctrl_buf,
	    uwifi_obsd_wait_complete, NULL, UWIFI_OBSD_CTRL_TIMEOUT_MS);
	usb->stat_submits++;
	status = LIBUSB_TRANSFER_COMPLETED;
	actual = 0;
	rc = uwifi_obsd_submit_wait(usb, xfer, UWIFI_OBSD_CTRL_TIMEOUT_MS,
	    &status, &actual, &leaked, &xfer_us, &wait_us);
	if (!leaked)
		libusb_free_transfer(xfer);
	if (rc == 0 && status != LIBUSB_TRANSFER_COMPLETED)
		rc = map_transfer_status((enum libusb_transfer_status)status);
	if (rc == 0 && is_in && setup->wLength != 0) {
		/*
		 * The OpenBSD backend reports the data-stage length only; the
		 * 8-byte setup packet is not part of actual_length (unlike the
		 * FreeBSD base libusb used by the branch below).
		 */
		if (actual < 0)
			actual = 0;
		if (actual < (int)setup->wLength) {
			rc = -LKPI_USB_BE_ERR_SHORT;
		} else {
			memcpy(buffer, ctrl_buf + LIBUSB_CONTROL_SETUP_SIZE,
			    setup->wLength);
		}
	}
	if (usb->debug)
		fprintf(stderr, "[usb] openbsd: ctrl bm=%02x req=%02x "
		    "val=%04x idx=%04x len=%u rc=%d actual=%d %lluus\n",
		    setup->bmRequestType, setup->bRequest, setup->wValue,
		    setup->wIndex, (unsigned)setup->wLength, rc, actual,
		    (unsigned long long)(now_us() - t0));
	/* the transfer no longer reads ctrl_buf once its completion ran (and a
	 * leaked wait only keeps the libusb transfer, whose callback does not
	 * touch the buffer), so the buffer is freed in both cases */
	free(ctrl_buf);
	return rc;
}

/* an async control URB staged by the engine: complete it here, exactly once */
static int
uwifi_obsd_control_urb(struct uwifi_libusb *usb, struct lkpi_usb_be_urb *be)
{
	const struct lkpi_usb_setup_packet *s = be->setup;
	int rc;

	rc = uwifi_obsd_control_transfer(usb, s, be->transfer_buffer);
	be->actual_length = rc == 0 ? s->wLength : 0;
	be->errorcode = rc;
	if (be->complete != NULL) {
		be->complete(be->arg, rc == 0 ? (int)s->wLength : 0);
		return 0;
	}
	return rc;
}

/* the engine's synchronous bulk/interrupt lane: block in this thread and
 * report the result, never call complete */
static int
uwifi_obsd_sync_urb(struct uwifi_libusb *usb, struct uwifi_libusb_ep *ep,
    struct lkpi_usb_be_urb *be)
{
	struct libusb_transfer *xfer;
	bool leaked = false;
	int rc, status, actual;
	uint64_t xfer_us = 0, wait_us = 0;

	xfer = libusb_alloc_transfer(0);
	if (xfer == NULL)
		return -LKPI_USB_BE_ERR_NOMEM;
	if (ep->type == USB_ENDPOINT_XFER_INT) {
		libusb_fill_interrupt_transfer(xfer, usb->dev.handle, ep->addr,
		    be->transfer_buffer, (int)be->transfer_buffer_length,
		    uwifi_obsd_wait_complete, NULL, (int)be->timeout);
	} else {
		libusb_fill_bulk_transfer(xfer, usb->dev.handle, ep->addr,
		    be->transfer_buffer, (int)be->transfer_buffer_length,
		    uwifi_obsd_wait_complete, NULL, (int)be->timeout);
	}
	usb->stat_submits++;
	status = LIBUSB_TRANSFER_COMPLETED;
	actual = 0;
	rc = uwifi_obsd_submit_wait(usb, xfer, (int)be->timeout, &status,
	    &actual, &leaked, &xfer_us, &wait_us);
	if (!leaked)
		libusb_free_transfer(xfer);
	if (rc == 0 && status != LIBUSB_TRANSFER_COMPLETED)
		rc = map_transfer_status((enum libusb_transfer_status)status);
	be->actual_length = actual > 0 ? (size_t)actual : 0;
	be->errorcode = rc;
	return rc;
}

/* the backend arm of the engine's submit: OpenBSD never performs the transfer
 * in the caller for the async lane, it only queues it for the endpoint worker */
static int
uwifi_libusb_submit_urb_obsd(struct uwifi_libusb *usb,
    struct uwifi_libusb_ep *ep, struct lkpi_usb_be_urb *be)
{
	struct uwifi_libusb_worker *w;
	struct uwifi_libusb_qitem *q;

	if (be->setup != NULL && ep->type == USB_ENDPOINT_XFER_CONTROL)
		return uwifi_obsd_control_urb(usb, be);
	/* synchronous lane (complete == NULL): block, report the result */
	if (be->complete == NULL) {
		if (be->timeout == 0)
			return -LKPI_USB_BE_ERR_INVAL;
		return uwifi_obsd_sync_urb(usb, ep, be);
	}
	if (be->timeout != 0)
		return -LKPI_USB_BE_ERR_INVAL;	/* async means timeout 0 */

	/* asynchronous bulk/interrupt lane: enqueue, wake the worker, return */
	w = ep->worker;
	if (w == NULL || !w->started)
		return -LKPI_USB_BE_ERR_NODEV;
	q = calloc(1, sizeof(*q));
	if (q == NULL)
		return -LKPI_USB_BE_ERR_NOMEM;
	q->be = be;
	q->buf = be->transfer_buffer;
	q->len = be->transfer_buffer_length;
	q->addr = ep->addr;
	q->type = ep->type;
	q->refs = 1;
	pthread_mutex_lock(&w->lock);
	if (w->stop) {
		pthread_mutex_unlock(&w->lock);
		free(q);
		return -LKPI_USB_BE_ERR_SHUTDOWN;
	}
	be->hcpriv = q;
	be->actual_length = 0;
	be->errorcode = 0;
	if (w->tail != NULL)
		w->tail->next = q;
	else
		w->head = q;
	w->tail = q;
	pthread_cond_signal(&w->cond);
	pthread_mutex_unlock(&w->lock);
	return 0;
}

/*
 * Kill has no libusb_cancel_transfer() to call on OpenBSD (NOT_SUPPORTED).
 * The queue item's cancel flag makes the worker deliver the one completion
 * itself: queued items are retired on dequeue, an in-flight IN transfer is
 * retired within one poll slice (200 ms), an in-flight OUT after its one-shot
 * timeout (1000 ms).  This waits bounded for that delivery so the engine's
 * kill-quiesce sees the completion it was promised; the URB is not freed here.
 */
static int
uwifi_libusb_kill_urb_obsd(void *ctx, struct lkpi_usb_be_urb *be)
{
	struct uwifi_libusb *usb = ctx;
	struct uwifi_libusb_ep *ep;
	struct uwifi_libusb_worker *w;
	struct uwifi_libusb_qitem *q;
	struct timespec ts;
	int rc = 0;

	(void)usb;
	if (be == NULL || be->ep == NULL)
		return -LKPI_USB_BE_ERR_INVAL;
	ep = be->ep->hcpriv;
	if (ep == NULL)
		return -LKPI_USB_BE_ERR_INVAL;
	w = ep->worker;
	if (w == NULL || !w->started)
		return 0;	/* nothing owned, nothing to cancel */

	pthread_mutex_lock(&w->lock);
	q = be->hcpriv;
	if (q == NULL) {
		/* the worker already delivered the completion; the engine's
		 * done path owns it now */
		pthread_mutex_unlock(&w->lock);
		return 0;
	}
	q->refs++;		/* this waiter's reference */
	q->cancelled = 1;
	w->kill_n++;
	pthread_cond_broadcast(&w->cond);
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += (time_t)((UWIFI_OBSD_KILL_WAIT_MS + 999) / 1000);
	while (!q->retired) {
		if (pthread_cond_timedwait(&w->cond, &w->lock, &ts) != 0)
			break;
	}
	if (!q->retired) {
		fprintf(stderr, "[usb] openbsd: kill wait abandoned ep=0x%02x "
		    "(worker stalled?)\n", q->addr);
		rc = -LKPI_USB_BE_ERR_TIMEOUT;
	}
	pthread_mutex_unlock(&w->lock);
	uwifi_obsd_qput(w, q);
	return rc;
}
#endif /* __OpenBSD__ */


static int
uwifi_libusb_submit_urb(void *ctx, struct lkpi_usb_be_urb *be)
{
	struct uwifi_libusb *usb = ctx;
	struct uwifi_libusb_ep *ep;

	if (usb == NULL || be == NULL || be->ep == NULL)
		return -LKPI_USB_BE_ERR_INVAL;
	ep = be->ep->hcpriv;
	if (ep == NULL)
		return -LKPI_USB_BE_ERR_INVAL;

#ifdef __OpenBSD__
	/*
	 * The synchronous OpenBSD libusb backend must not run an async transfer
	 * in the submitting thread (the engine's drain thread would block), so
	 * the async lane only queues it for the endpoint worker; the control
	 * and synchronous lanes block in the submitting thread by contract.
	 */
	return uwifi_libusb_submit_urb_obsd(usb, ep, be);
#else
	int rc;

	/* Control transfers the engine stages through the sync lane; an async
	 * control URB is served synchronously here (the driver's control path
	 * uses usb_control_msg, not this lane). */
	if (be->setup != NULL && ep->type == USB_ENDPOINT_XFER_CONTROL) {
		const struct lkpi_usb_setup_packet *s = be->setup;

		rc = libusb_control_transfer(usb->dev.handle,
		    s->bmRequestType, s->bRequest, s->wValue, s->wIndex,
		    be->transfer_buffer, s->wLength, 5000);
		be->actual_length = rc > 0 ? (u32)rc : 0;
		be->errorcode = rc >= 0 ? 0 : map_libusb_error(rc);
#ifdef __FreeBSD__
		if (be->complete != NULL) {
			/* async control URB (the driver's usb_control_msg wait):
			 * the result is delivered through the engine's completion
			 * instead of the submit return */
			be->complete(be->arg,
			    rc > 0 ? rc : 0);
			return 0;
		}
#endif
		return rc >= 0 ? 0 : be->errorcode;
	}

	/* Synchronous lane: the caller blocks for the result. */
	if (be->timeout != 0) {
#ifndef __FreeBSD__
		/* Upstream libusb: the blocking helpers are safe next to the
		 * backend's event thread. */
		int actual = 0;

		if (ep->type == USB_ENDPOINT_XFER_INT) {
			rc = libusb_interrupt_transfer(usb->dev.handle, ep->addr,
			    be->transfer_buffer,
			    (int)be->transfer_buffer_length, &actual,
			    (int)be->timeout);
		} else {
			rc = libusb_bulk_transfer(usb->dev.handle, ep->addr,
			    be->transfer_buffer,
			    (int)be->transfer_buffer_length, &actual,
			    (int)be->timeout);
		}
		be->actual_length = actual > 0 ? (size_t)actual : 0;
		be->errorcode = rc >= 0 ? 0 : map_libusb_error(rc);
		return rc >= 0 ? 0 : be->errorcode;
#else
		struct libusb_transfer *xfer;
		int actual = 0;

		xfer = libusb_alloc_transfer(0);
		if (xfer == NULL)
			return -LKPI_USB_BE_ERR_NOMEM;
		if (ep->type == USB_ENDPOINT_XFER_INT) {
			libusb_fill_interrupt_transfer(xfer, usb->dev.handle,
			    ep->addr, be->transfer_buffer,
			    (int)be->transfer_buffer_length, sync_xfer_complete,
			    NULL, (int)be->timeout);
		} else {
			libusb_fill_bulk_transfer(xfer, usb->dev.handle,
			    ep->addr, be->transfer_buffer,
			    (int)be->transfer_buffer_length, sync_xfer_complete,
			    NULL, (int)be->timeout);
		}
		rc = uwifi_libusb_sync_xfer(usb, xfer, (int)be->timeout,
		    &actual);
		libusb_free_transfer(xfer);
		be->actual_length = actual > 0 ? (size_t)actual : 0;
		be->errorcode = rc;
		return rc;
#endif
	}

	/* Asynchronous bulk/interrupt lane. */
	{
		struct uwifi_libusb_xfer *x;
		struct libusb_transfer *xfer;

		x = calloc(1, sizeof(*x));
		if (x == NULL)
			return -LKPI_USB_BE_ERR_NOMEM;
		xfer = libusb_alloc_transfer(0);
		if (xfer == NULL) {
			free(x);
			return -LKPI_USB_BE_ERR_NOMEM;
		}
		x->be = be;
		x->xfer = xfer;
		x->usb = usb;
		if (ep->type == USB_ENDPOINT_XFER_INT) {
			libusb_fill_interrupt_transfer(xfer, usb->dev.handle,
			    ep->addr, be->transfer_buffer,
			    (int)be->transfer_buffer_length, xfer_complete,
			    x, 0);
		} else {
			libusb_fill_bulk_transfer(xfer, usb->dev.handle,
			    ep->addr, be->transfer_buffer,
			    (int)be->transfer_buffer_length, xfer_complete,
			    x, 0);
		}
		be->hcpriv = x;
		rc = libusb_submit_transfer(xfer);
		if (rc != 0) {
			be->hcpriv = NULL;
			libusb_free_transfer(xfer);
			free(x);
			be->errorcode = map_libusb_error(rc);
			return be->errorcode;
		}
	}
	return 0;
#endif /* __OpenBSD__ */
}

static int
uwifi_libusb_kill_urb(void *ctx, struct lkpi_usb_be_urb *be)
{
#ifdef __OpenBSD__
	/* no libusb_cancel_transfer() on this backend: the endpoint worker
	 * delivers the cancellation through the queue item's cancel flag */
	return uwifi_libusb_kill_urb_obsd(ctx, be);
#else
	struct uwifi_libusb_xfer *x;

	(void)ctx;
	if (be == NULL)
		return -LKPI_USB_BE_ERR_INVAL;
	x = be->hcpriv;
	if (x == NULL)
		return 0;	/* nothing owned, nothing to cancel */
	return libusb_cancel_transfer(x->xfer) == 0 ? 0 :
	    -LKPI_USB_BE_ERR_NODEV;
#endif
}

static int
uwifi_libusb_control_transfer(void *ctx, struct lkpi_usb_be_hubport *port,
    const struct lkpi_usb_setup_packet *setup, void *buffer)
{
	struct uwifi_libusb *usb = ctx;

	(void)port;
	if (usb == NULL || setup == NULL)
		return -LKPI_USB_BE_ERR_INVAL;
#if defined(__OpenBSD__)
	/*
	 * The synchronous OpenBSD backend does the transfer inside
	 * libusb_submit_transfer() in the caller's thread and signals the
	 * completion for the event thread; run it through that pattern so the
	 * event thread stays the only libusb event pump (never
	 * libusb_control_transfer() here).
	 */
	return uwifi_obsd_control_transfer(usb, setup, buffer);
#elif !defined(__FreeBSD__)
	int rc;

	/* Upstream libusb: the blocking helper is the transport that the
	 * known-good self-test path used, and it is safe next to the backend's
	 * event thread. */
	rc = libusb_control_transfer(usb->dev.handle, setup->bmRequestType,
	    setup->bRequest, setup->wValue, setup->wIndex, buffer,
	    setup->wLength, 5000);
	if (rc < 0)
		return map_libusb_error(rc);
	if (setup->wLength != 0 && rc != (int)setup->wLength)
		return -LKPI_USB_BE_ERR_SHORT;
	return 0;
#else
	struct libusb_transfer *xfer;
	uint8_t *ctrl_buf;
	bool is_in;
	uint64_t t0 = now_us();
	int actual = 0;
	int data_actual;
	int rc;

	/*
	 * The control transfer's buffer is the 8-byte setup followed by the
	 * data stage.  libusb upstream and FreeBSD base both take that combined
	 * buffer in libusb_fill_control_transfer(), so one six-argument form
	 * builds for both targets.
	 */
	ctrl_buf = calloc(1, LIBUSB_CONTROL_SETUP_SIZE + setup->wLength);
	if (ctrl_buf == NULL)
		return -LKPI_USB_BE_ERR_NOMEM;
	libusb_fill_control_setup(ctrl_buf, setup->bmRequestType,
	    setup->bRequest, setup->wValue, setup->wIndex, setup->wLength);
	is_in = (setup->bmRequestType & 0x80) != 0;
	if (!is_in && setup->wLength != 0)
		memcpy(ctrl_buf + LIBUSB_CONTROL_SETUP_SIZE, buffer,
		    setup->wLength);
	xfer = libusb_alloc_transfer(0);
	if (xfer == NULL) {
		free(ctrl_buf);
		return -LKPI_USB_BE_ERR_NOMEM;
	}
	libusb_fill_control_transfer(xfer, usb->dev.handle, ctrl_buf,
	    sync_xfer_complete, NULL, 5000);
	rc = uwifi_libusb_sync_xfer(usb, xfer, 5000, &actual);
	libusb_free_transfer(xfer);
	if (rc == 0 && is_in && setup->wLength != 0) {
		data_actual = actual - LIBUSB_CONTROL_SETUP_SIZE;
		if (data_actual < 0)
			data_actual = 0;
		if (data_actual < (int)setup->wLength) {
			rc = -LKPI_USB_BE_ERR_SHORT;
		} else {
			memcpy(buffer, ctrl_buf + LIBUSB_CONTROL_SETUP_SIZE,
			    setup->wLength);
		}
	}
	if (usb->debug)
		fprintf(stderr,
		    "[usb] ctrl bm=%02x req=%02x val=%04x idx=%04x len=%u "
		    "rc=%d actual=%d %lluus\n",
		    setup->bmRequestType, setup->bRequest, setup->wValue,
		    setup->wIndex, (unsigned)setup->wLength, rc, actual,
		    (unsigned long long)(now_us() - t0));
	free(ctrl_buf);
	if (rc < 0)
		return rc;
	return 0;
#endif
}

/*
 * The engine's async completions are the "controller interrupt".  A
 * dedicated event thread is that interrupt: it is cheaper and less timing
 * dependent than making the engine's drain thread poll the libusb context.
 */
static void *
uwifi_libusb_event_thread(void *arg)
{
	struct uwifi_libusb *usb = arg;

	while (!usb->stop) {
		struct timeval tv = { 0, 200000 };
		int rc;

		errno = 0;
		rc = libusb_handle_events_timeout(usb->dev.libusb, &tv);
		usb->evt_loops++;
		usb->last_loop_us = now_us();
		if (rc != 0) {
			usb->evt_errors++;
			usb->last_evt_rc = rc;
			usb->last_evt_errno = errno;
		}
	}
	return NULL;
}

static const struct lkpi_usb_be_ops uwifi_libusb_ops = {
	.submit_urb = uwifi_libusb_submit_urb,
	.kill_urb = uwifi_libusb_kill_urb,
	.control_transfer = uwifi_libusb_control_transfer,
	.poll = NULL,	/* the event thread is the completion source */
};

/* ------------------------------------------------------------------ */
/* ZeroCD persona switch and device construction                       */
/* ------------------------------------------------------------------ */

#define UWIFI_ZEROCD_VID	0x0bda
#define UWIFI_ZEROCD_PID	0x1a2b
#define UWIFI_WIFI_VID		0x0bda
#define UWIFI_WIFI_PID		0xc820

static int
libusb_find(libusb_context *ctx, uint16_t vid, uint16_t pid,
    libusb_device **out_dev)
{
	libusb_device **list;
	ssize_t n;
	ssize_t i;

	n = libusb_get_device_list(ctx, &list);
	if (n < 0)
		return (int)n;
	for (i = 0; i < n; i++) {
		struct libusb_device_descriptor d;

		if (libusb_get_device_descriptor(list[i], &d) != 0)
			continue;
		if (d.idVendor == vid && d.idProduct == pid) {
			*out_dev = list[i];
			libusb_ref_device(*out_dev);
			libusb_free_device_list(list, 1);
			return 0;
		}
	}
	libusb_free_device_list(list, 1);
	return LIBUSB_ERROR_NOT_FOUND;
}

/*
 * The RTL8821CU arrives as a mass-storage "ZeroCD" device.  Send the SCSI
 * START/STOP UNIT with LoEj=1 and read the 13-byte CSW; the device
 * re-enumerates as the WiFi persona.
 */
static int
zerocd_switch(libusb_context *ctx)
{
	static const unsigned char cbw[31] = {
		0x55, 0x53, 0x42, 0x43,		/* USBC */
		0x12, 0x34, 0x56, 0x78,		/* tag */
		0x00, 0x00, 0x00, 0x00,		/* length */
		0x00,				/* flags: OUT */
		0x00,				/* LUN */
		0x06,				/* CBWCB length */
		0x1b, 0x00, 0x00, 0x00, 0x02, 0x00,	/* START STOP */
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00,
	};
	libusb_device *dev = NULL;
	libusb_device_handle *h = NULL;
	unsigned char csw[13];
	int rc;
	int sent = 0;

	if (libusb_find(ctx, UWIFI_ZEROCD_VID, UWIFI_ZEROCD_PID, &dev) != 0)
		return 0;	/* already switched or absent */
	rc = libusb_open(dev, &h);
	libusb_unref_device(dev);
	if (rc != 0)
		return rc;
	(void)libusb_set_auto_detach_kernel_driver(h, 1);
	if (libusb_claim_interface(h, 0) == 0) {
		/* first bulk-OUT endpoint of the mass-storage interface */
		struct libusb_config_descriptor *cfg = NULL;

		if (libusb_get_active_config_descriptor(
		    libusb_get_device(h), &cfg) == 0) {
			uint8_t out_ep = 0, in_ep = 0;
			const struct libusb_interface *itf;
			const struct libusb_interface_descriptor *alt;
			int e;

			itf = &cfg->interface[0];
			alt = &itf->altsetting[0];
			for (e = 0; e < alt->bNumEndpoints; e++) {
				uint8_t addr = alt->endpoint[e].
				    bEndpointAddress;
				uint8_t type = alt->endpoint[e].
				    bmAttributes & 0x03;

				if (type != LIBUSB_TRANSFER_TYPE_BULK)
					continue;
				if ((addr & LIBUSB_ENDPOINT_DIR_MASK) ==
				    LIBUSB_ENDPOINT_OUT)
					out_ep = addr;
				else
					in_ep = addr;
			}
			if (in_ep == 0 && out_ep != 0)
				in_ep = out_ep | LIBUSB_ENDPOINT_IN;
			if (out_ep != 0 && in_ep != 0) {
				int actual = 0;

				/* The status stage is not optional: the
				 * device does not flip until the 13-byte CSW
				 * has been consumed. */
				rc = libusb_bulk_transfer(h, out_ep,
				    (unsigned char *)cbw, sizeof(cbw),
				    &actual, 1000);
				if (rc == 0 && actual == (int)sizeof(cbw)) {
					(void)libusb_bulk_transfer(h, in_ep,
					    csw, sizeof(csw), &actual, 1000);
					sent = 1;
				}
			}
			libusb_free_config_descriptor(cfg);
		}
		libusb_release_interface(h, 0);
	}
	libusb_close(h);
	if (sent)
		uwifi_sleep_ms(1500);
	return sent ? 0 : LIBUSB_ERROR_OTHER;
}

static uint8_t
map_speed(enum libusb_speed speed)
{
	switch (speed) {
	case LIBUSB_SPEED_LOW:
		return USB_SPEED_LOW;
	case LIBUSB_SPEED_FULL:
		return USB_SPEED_FULL;
	case LIBUSB_SPEED_HIGH:
		return USB_SPEED_HIGH;
	case LIBUSB_SPEED_SUPER:
		return USB_SPEED_SUPER;
	case LIBUSB_SPEED_SUPER_PLUS:
		return USB_SPEED_SUPER_PLUS;
	case LIBUSB_SPEED_UNKNOWN:
	default:
		return USB_SPEED_UNKNOWN;
	}
}

static int
build_kernel_device(struct uwifi_libusb *usb, libusb_device *ldev)
{
	struct libusb_config_descriptor *cfg = NULL;
	const struct libusb_interface *itf = NULL;
	const struct libusb_interface_descriptor *alt = NULL;
	struct libusb_device_descriptor dd;
	int found = 0;
	int i, e;
	int rc;

	rc = libusb_get_device_descriptor(ldev, &dd);
	if (rc != 0)
		return rc;
	rc = libusb_get_active_config_descriptor(ldev, &cfg);
	if (rc != 0)
		return rc;

	for (i = 0; i < (int)cfg->bNumInterfaces; i++) {
		const struct libusb_interface *candidate = &cfg->interface[i];
		const struct libusb_interface_descriptor *a =
		    &candidate->altsetting[0];
		int bulk_in = 0, bulk_out = 0;
		int preferred = (a->bInterfaceNumber == 2);

		for (e = 0; e < a->bNumEndpoints; e++) {
			if ((a->endpoint[e].bmAttributes & 0x03) !=
			    LIBUSB_TRANSFER_TYPE_BULK)
				continue;
			if (a->endpoint[e].bEndpointAddress &
			    LIBUSB_ENDPOINT_IN)
				bulk_in++;
			else
				bulk_out++;
		}
		if (bulk_in && bulk_out) {
			if (!found || preferred) {
				itf = candidate;
				alt = a;
				found = 1;
			}
			if (preferred)
				break;
		}
	}
	if (!found) {
		libusb_free_config_descriptor(cfg);
		return LIBUSB_ERROR_NOT_FOUND;
	}

	memset(&usb->udev, 0, sizeof(usb->udev));
	memset(&usb->intf, 0, sizeof(usb->intf));
	memset(&usb->alt, 0, sizeof(usb->alt));
	memset(&usb->config, 0, sizeof(usb->config));
	memset(usb->heps, 0, sizeof(usb->heps));
	memset(usb->eps, 0, sizeof(usb->eps));
	memset(usb->ep_ctx, 0, sizeof(usb->ep_ctx));

	usb->config.desc.bLength = cfg->bLength;
	usb->config.desc.bDescriptorType = cfg->bDescriptorType;
	usb->config.desc.bNumInterfaces = cfg->bNumInterfaces;
	usb->config.desc.bConfigurationValue = cfg->bConfigurationValue;
	usb->config.desc.bmAttributes = cfg->bmAttributes;
	usb->config.desc.bMaxPower = cfg->MaxPower;

	usb->alt.desc.bInterfaceNumber = alt->bInterfaceNumber;
	usb->alt.desc.bAlternateSetting = alt->bAlternateSetting;
	usb->alt.desc.bNumEndpoints = alt->bNumEndpoints;
	usb->alt.desc.bInterfaceClass = alt->bInterfaceClass;
	usb->alt.desc.bInterfaceSubClass = alt->bInterfaceSubClass;
	usb->alt.desc.bInterfaceProtocol = alt->bInterfaceProtocol;
	usb->alt.num_endpoints = alt->bNumEndpoints;
	usb->alt.endpoint = usb->heps;

	for (e = 0; e < alt->bNumEndpoints && e < UWIFI_MAX_EPS; e++) {
		usb->heps[e].desc.bLength = alt->endpoint[e].bLength;
		usb->heps[e].desc.bDescriptorType =
		    alt->endpoint[e].bDescriptorType;
		usb->heps[e].desc.bEndpointAddress =
		    alt->endpoint[e].bEndpointAddress;
		usb->heps[e].desc.bmAttributes =
		    alt->endpoint[e].bmAttributes;
		usb->heps[e].desc.wMaxPacketSize =
		    alt->endpoint[e].wMaxPacketSize;
		usb->heps[e].desc.bInterval = alt->endpoint[e].bInterval;
		usb->heps[e].hcpriv = &usb->eps[e];
		usb->ep_ctx[e].addr = alt->endpoint[e].bEndpointAddress;
		usb->ep_ctx[e].type = alt->endpoint[e].bmAttributes & 0x03;
		usb->eps[e].hcpriv = &usb->ep_ctx[e];
		usb->eps[e].data_toggle = 0;
	}

	usb->udev.descriptor.bLength = dd.bLength;
	usb->udev.descriptor.bDescriptorType = dd.bDescriptorType;
	usb->udev.descriptor.bcdUSB = dd.bcdUSB;
	usb->udev.descriptor.bDeviceClass = dd.bDeviceClass;
	usb->udev.descriptor.bDeviceSubClass = dd.bDeviceSubClass;
	usb->udev.descriptor.bDeviceProtocol = dd.bDeviceProtocol;
	usb->udev.descriptor.bMaxPacketSize0 = dd.bMaxPacketSize0;
	usb->udev.descriptor.idVendor = dd.idVendor;
	usb->udev.descriptor.idProduct = dd.idProduct;
	usb->udev.descriptor.bcdDevice = dd.bcdDevice;
	usb->udev.descriptor.iManufacturer = dd.iManufacturer;
	usb->udev.descriptor.iProduct = dd.iProduct;
	usb->udev.descriptor.iSerialNumber = dd.iSerialNumber;
	usb->udev.descriptor.bNumConfigurations = dd.bNumConfigurations;
	usb->udev.speed = map_speed(libusb_get_device_speed(ldev));
	usb->udev.devnum = libusb_get_device_address(ldev);
	usb->udev.state = USB_STATE_CONFIGURED;
	usb->udev.actconfig = &usb->config;
	usb->udev._hport = &usb->hport;
	usb->udev._intf = &usb->intf;
	usb->udev._vendor = dd.idVendor;
	usb->udev._product = dd.idProduct;

	usb->intf.cur_altsetting = &usb->alt;
	usb->intf.altsetting = &usb->alt;
	usb->intf.num_altsetting = 1;
	usb->intf.udev = &usb->udev;
	usb->intf.claimed = true;

	usb->hport.hcpriv = &usb->dev;
	usb->hport.port = 1;
	usb->ep0_ctx.addr = 0;
	usb->ep0_ctx.type = USB_ENDPOINT_XFER_CONTROL;
	usb->ep0.hcpriv = &usb->ep0_ctx;
	usb->hport.ep0 = usb->ep0;

	usb->dev.interface = alt->bInterfaceNumber;
	usb->dev.config_value = cfg->bConfigurationValue;
	usb->dev.vid = dd.idVendor;
	usb->dev.pid = dd.idProduct;

	{
		int k;

		fprintf(stderr, "usb: interface %u alt %u endpoints %u:",
		    alt->bInterfaceNumber, alt->bAlternateSetting,
		    alt->bNumEndpoints);
		for (k = 0; k < alt->bNumEndpoints; k++)
			fprintf(stderr, " 0x%02x/%u",
			    alt->endpoint[k].bEndpointAddress,
			    alt->endpoint[k].bmAttributes & 0x03);
		fprintf(stderr, "\n");
	}

	libusb_free_config_descriptor(cfg);
	return 0;
}

/* ------------------------------------------------------------------ */
/* public API                                                          */
/* ------------------------------------------------------------------ */

struct uwifi_libusb *
uwifi_libusb_open(uint16_t vid, uint16_t pid, char *err, size_t errlen)
{
	struct uwifi_libusb *usb;
	libusb_device *ldev = NULL;
	libusb_device_handle *handle = NULL;
	const char *debug, *stats;
	int rc;
	int i;

	usb = calloc(1, sizeof(*usb));
	if (usb == NULL) {
		snprintf(err, errlen, "out of memory");
		return NULL;
	}
	rc = libusb_init(&usb->dev.libusb);
	if (rc != 0) {
		snprintf(err, errlen, "libusb_init: %s",
		    libusb_error_name(rc));
		free(usb);
		return NULL;
	}
	if (libusb_find(usb->dev.libusb, vid, pid, &ldev) != 0) {
		/*
		 * The ZeroCD persona belongs to the 8821CU only.  For any other
		 * radio the absent PID means "not attached"; do not run the
		 * eject and do not wait for a re-enumeration that cannot come.
		 */
		if (vid != UWIFI_WIFI_VID || pid != UWIFI_WIFI_PID) {
			snprintf(err, errlen, "device %04x:%04x not found",
			    vid, pid);
			libusb_exit(usb->dev.libusb);
			free(usb);
			return NULL;
		}
		rc = zerocd_switch(usb->dev.libusb);
		if (rc != 0) {
			snprintf(err, errlen,
			    "device %04x:%04x not found (ZeroCD switch rc=%d)",
			    vid, pid, rc);
			libusb_exit(usb->dev.libusb);
			free(usb);
			return NULL;
		}
		for (i = 0; i < 20; i++) {
			if (libusb_find(usb->dev.libusb, vid, pid,
			    &ldev) == 0)
				break;
			uwifi_sleep_ms(150);
		}
		if (ldev == NULL) {
			snprintf(err, errlen,
			    "device did not re-enumerate as %04x:%04x",
			    vid, pid);
			libusb_exit(usb->dev.libusb);
			free(usb);
			return NULL;
		}
	}
	rc = libusb_open(ldev, &handle);
	libusb_unref_device(ldev);
	if (rc != 0) {
		snprintf(err, errlen, "libusb_open: %s",
		    libusb_error_name(rc));
		libusb_exit(usb->dev.libusb);
		free(usb);
		return NULL;
	}
	usb->dev.handle = handle;
	(void)libusb_set_auto_detach_kernel_driver(handle, 1);

	rc = build_kernel_device(usb,
	    libusb_get_device(handle));
	if (rc != 0) {
		snprintf(err, errlen, "no WiFi interface with bulk endpoints");
		libusb_close(handle);
		libusb_exit(usb->dev.libusb);
		free(usb);
		return NULL;
	}
	rc = libusb_claim_interface(handle, usb->dev.interface);
	if (rc != 0) {
		snprintf(err, errlen, "claim interface %u: %s",
		    usb->dev.interface, libusb_error_name(rc));
		libusb_close(handle);
		libusb_exit(usb->dev.libusb);
		free(usb);
		return NULL;
	}

	lkpi_usb_be_register(&uwifi_libusb_ops, usb);
	/*
	 * The asynchronously completed lane plus the engine's callback drain is
	 * the working shape for this backend on every platform.  The engine's
	 * blocking lane never runs the driver's URB callbacks: no TX status
	 * arrives (the tunnel's completion reaper then has to cover every
	 * frame) and the RX URBs time out.  FreeBSD base libusb additionally
	 * cannot share its synchronous-helper event pump with this backend's
	 * event thread, so the async lane is mandatory there; on upstream
	 * libusb the async lane is what the radio gate was proven with.
	 */
	lkpi_usb_force_sync_set(false);
	usb->stop = 0;
	/* values, not presence: "=0" must mean off */
	debug = getenv("UWIFI_LIBUSB_DEBUG");
	stats = getenv("UWIFI_USB_STATS");
	usb->debug = (debug != NULL && debug[0] != '0');
	usb->usb_stats = (stats != NULL && stats[0] != '0');
	if (pthread_create(&usb->event_thread, NULL,
	    uwifi_libusb_event_thread, usb) != 0) {
		snprintf(err, errlen, "cannot start libusb event thread");
		libusb_release_interface(handle, usb->dev.interface);
		libusb_close(handle);
		libusb_exit(usb->dev.libusb);
		free(usb);
		return NULL;
	}
	usb->event_thread_started = 1;
	g_uwifi_usb = usb;
#ifdef __OpenBSD__
	/*
	 * Start one worker per non-control endpoint now that the event thread
	 * can deliver their completion callbacks.  A failure here tears the
	 * half-open handle down through the normal close sequence (the worker
	 * stop below stops whatever did start).  Worker threads run until
	 * uwifi_libusb_close(); the self-test's _exit() path ends the process
	 * without one.
	 */
	if (uwifi_obsd_workers_start(usb) != 0) {
		snprintf(err, errlen, "cannot start OpenBSD endpoint workers");
		uwifi_libusb_close(usb);
		return NULL;
	}
#endif
	return usb;
}

struct usb_interface *
uwifi_libusb_interface(struct uwifi_libusb *usb)
{
	return &usb->intf;
}

void
uwifi_libusb_close(struct uwifi_libusb *usb)
{
	if (usb == NULL)
		return;
#ifdef __OpenBSD__
	/*
	 * Stop and join the endpoint workers before the event thread goes away:
	 * an in-flight transfer gives up within one transfer timeout and every
	 * queued URB is completed with SHUTDOWN, so the engine is never left
	 * owning a transfer this backend will not report.  No worker may touch
	 * usb after this point.
	 */
	uwifi_obsd_workers_stop(usb);
#endif
	if (usb->event_thread_started) {
		usb->stop = 1;
		pthread_join(usb->event_thread, NULL);
		usb->event_thread_started = 0;
	}
	if (usb->dev.handle != NULL) {
		libusb_release_interface(usb->dev.handle, usb->dev.interface);
		libusb_close(usb->dev.handle);
	}
	if (usb->dev.libusb != NULL)
		libusb_exit(usb->dev.libusb);
	g_uwifi_usb = NULL;
	free(usb);
}
