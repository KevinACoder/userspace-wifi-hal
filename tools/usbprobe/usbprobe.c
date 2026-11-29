// SPDX-License-Identifier: BSD-3-Clause
/*
 * usbprobe -- vendor control-transfer probe for the RTL8821CU (0bda:c820).
 *
 * The adapter may enumerate first as a ZeroCD mass-storage device
 * (0bda:1a2b); this tool performs the same persona switch as the HAL and
 * then issues a fixed number of vendor register reads (bmRequestType 0xC0,
 * bRequest 0x05, wIndex 0, 4-byte data stage, 1 s timeout).  Three submit
 * shapes are supported so the caller can separate the USB stack from
 * libusb/event-loop behaviour:
 *
 *   sync    libusb_control_transfer() in the calling thread
 *   async   submit + pump libusb events in the calling thread
 *   thread  submit + a dedicated event thread + semaphore wait
 *
 * The JSON line on stdout is the machine-readable result; diagnostics go to
 * stderr.  The tool does not link the HAL and does not load firmware.
 *
 * Exit codes: 0 all requested modes clean, 1 transfer timeouts/errors,
 * 2 device setup failure.
 */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <inttypes.h>
#include <libusb.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <sys/utsname.h>
#include <time.h>

#define ZEROCD_VID 0x0bda
#define ZEROCD_PID 0x1a2b
#define WIFI_VID 0x0bda
#define WIFI_PID 0xc820
#define WIFI_INTERFACE 2
#define WIFI_BULK_IN 0x84
#define BULK_IN_LEN 4096

static const uint16_t k_addrs[] = { 0x0005, 0x0020, 0x007c, 0x00f5, 0x1080 };
#define N_ADDRS ((int)(sizeof(k_addrs) / sizeof(k_addrs[0])))

struct mode_result {
	const char *name;
	int count;
	int ok;
	int timeout;
	int error;
	uint64_t *us;
	uint64_t evt_loops;
	uint64_t evt_errors;
	int abandoned;
};

struct dev_info {
	int bus;
	uint8_t ports[8];
	int nports;
	int speed;
	int interface;
	int endpoints;
	char vidpid[16];
};

struct bulk_result {
	int rc;
	int actual;
	uint64_t ms;
	int done;
};

struct probe_result {
	int eject_needed;
	int eject_rc;
	uint64_t eject_ms;
	struct dev_info dev;
	int have_dev;
	struct mode_result modes[3];
	int nmode;
	struct bulk_result bulk;
	int have_bulk;
	int reset_tried;
	int reset_recovered;
	int reset_timeouts;
	char setup_error[256];
	char label[64];
	char uname[256];
};

static uint64_t
now_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000000ULL) + ((uint64_t)ts.tv_nsec / 1000ULL);
}

static void
msleep(unsigned int ms)
{
	struct timespec ts;

	ts.tv_sec = ms / 1000;
	ts.tv_nsec = (long)(ms % 1000) * 1000000L;
	while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
		;
}

static int
find_dev(libusb_context *ctx, uint16_t vid, uint16_t pid, libusb_device **out)
{
	libusb_device **list;
	ssize_t n, i;
	int rc = LIBUSB_ERROR_NOT_FOUND;

	n = libusb_get_device_list(ctx, &list);
	if (n < 0)
		return (int)n;
	for (i = 0; i < n; i++) {
		struct libusb_device_descriptor dd;

		if (libusb_get_device_descriptor(list[i], &dd) != 0)
			continue;
		if (dd.idVendor == vid && dd.idProduct == pid) {
			*out = list[i];
			libusb_ref_device(*out);
			rc = 0;
			break;
		}
	}
	libusb_free_device_list(list, 1);
	return (rc);
}

/*
 * ZeroCD persona switch: SCSI START/STOP UNIT with LoEj=1, then consume the
 * 13-byte CSW (the device does not flip until the status stage is read).
 */
static int
zerocd_switch(libusb_context *ctx, int *sent_out)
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
	int rc, sent = 0;

	*sent_out = 0;
	if (find_dev(ctx, ZEROCD_VID, ZEROCD_PID, &dev) != 0)
		return (0);	/* already switched or absent */
	rc = libusb_open(dev, &h);
	libusb_unref_device(dev);
	if (rc != 0)
		return (rc);
	(void)libusb_set_auto_detach_kernel_driver(h, 1);
	if (libusb_claim_interface(h, 0) == 0) {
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
				uint8_t addr = alt->endpoint[e].bEndpointAddress;
				uint8_t type = alt->endpoint[e].bmAttributes & 0x03;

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

				rc = libusb_bulk_transfer(h, out_ep,
				    (unsigned char *)cbw, sizeof(cbw), &actual, 1000);
				if (rc == 0 && actual == (int)sizeof(cbw)) {
					(void)libusb_bulk_transfer(h, in_ep, csw,
					    sizeof(csw), &actual, 1000);
					sent = 1;
				}
			}
			libusb_free_config_descriptor(cfg);
		}
		(void)libusb_release_interface(h, 0);
	}
	libusb_close(h);
	if (sent)
		msleep(1500);
	*sent_out = sent;
	return (sent ? 0 : LIBUSB_ERROR_OTHER);
}

static int
open_wifi(libusb_context *ctx, libusb_device_handle **out, struct dev_info *di)
{
	libusb_device *dev = NULL;
	uint64_t deadline = now_us() + 10ULL * 1000000ULL;
	libusb_device_handle *h = NULL;
	int rc = LIBUSB_ERROR_NOT_FOUND;

	memset(di, 0, sizeof(*di));
	while (now_us() < deadline) {
		if (find_dev(ctx, WIFI_VID, WIFI_PID, &dev) == 0)
			break;
		msleep(250);
	}
	if (dev == NULL)
		return (LIBUSB_ERROR_NOT_FOUND);
	rc = libusb_open(dev, &h);
	if (rc != 0) {
		libusb_unref_device(dev);
		return (rc);
	}
	di->bus = libusb_get_bus_number(dev);
	di->nports = libusb_get_port_numbers(dev, di->ports, (int)sizeof(di->ports));
	if (di->nports <= 0)
		di->ports[0] = (uint8_t)libusb_get_port_number(dev);
	if (di->nports <= 0)
		di->nports = 1;
	di->speed = (int)libusb_get_device_speed(dev);
	snprintf(di->vidpid, sizeof(di->vidpid), "%04x:%04x", WIFI_VID, WIFI_PID);
	libusb_unref_device(dev);

	(void)libusb_set_auto_detach_kernel_driver(h, 1);
	rc = libusb_claim_interface(h, WIFI_INTERFACE);
	if (rc != 0) {
		/* Some kernels need the driver detached explicitly first. */
		(void)libusb_detach_kernel_driver(h, WIFI_INTERFACE);
		rc = libusb_claim_interface(h, WIFI_INTERFACE);
	}
	if (rc != 0) {
		libusb_close(h);
		return (rc);
	}
	di->interface = WIFI_INTERFACE;

	{
		struct libusb_config_descriptor *cfg = NULL;

		if (libusb_get_active_config_descriptor(
		    libusb_get_device(h), &cfg) == 0) {
			int i;

			di->endpoints = 0;
			for (i = 0; i < cfg->bNumInterfaces; i++) {
				const struct libusb_interface *itf = &cfg->interface[i];

				if (i != WIFI_INTERFACE)
					continue;
				di->endpoints = itf->altsetting[0].bNumEndpoints;
				break;
			}
			libusb_free_config_descriptor(cfg);
		}
	}
	*out = h;
	return (0);
}

/*
 * FreeBSD base libusb reports the control transfer's actual length including
 * the eight-byte setup stage; upstream libusb (and libusb_control_transfer())
 * reports the data stage only.  Both mean "four bytes of register data".
 */
static int
ctrl_actual_ok(int actual)
{
	return (actual == 4 || actual == LIBUSB_CONTROL_SETUP_SIZE + 4);
}

static void
record(struct mode_result *r, int idx, int rc, uint64_t us)
{
	r->us[idx] = us;
	if (rc == 0)
		r->ok++;
	else if (rc == LIBUSB_ERROR_TIMEOUT)
		r->timeout++;
	else
		r->error++;
}

static void
run_sync(libusb_device_handle *h, struct mode_result *r, int count, int timeout_ms)
{
	unsigned char buf[4];
	int i;

	for (i = 0; i < count; i++) {
		uint16_t addr = k_addrs[i % N_ADDRS];
		uint64_t t0, dt;
		int rc;

		t0 = now_us();
		rc = libusb_control_transfer(h, 0xC0, 0x05, addr, 0, buf,
		    sizeof(buf), timeout_ms);
		dt = now_us() - t0;
		record(r, i, rc == (int)sizeof(buf) ? 0 :
		    (rc == LIBUSB_ERROR_TIMEOUT ? LIBUSB_ERROR_TIMEOUT : LIBUSB_ERROR_IO),
		    dt);
	}
}

struct ctrl_cb_ctx {
	int done;
	int status;
	int actual;
	sem_t sem;
};

static void LIBUSB_CALL
ctrl_cb(struct libusb_transfer *t)
{
	struct ctrl_cb_ctx *c = t->user_data;

	c->status = t->status;
	c->actual = t->actual_length;
	c->done = 1;
	sem_post(&c->sem);
}

static struct libusb_transfer *
new_ctrl(libusb_device_handle *h, uint16_t addr, int timeout_ms,
    struct ctrl_cb_ctx **out_ctx, unsigned char **out_buf)
{
	struct libusb_transfer *t;
	struct ctrl_cb_ctx *c;
	unsigned char *buf;

	t = libusb_alloc_transfer(0);
	c = calloc(1, sizeof(*c));
	buf = calloc(1, LIBUSB_CONTROL_SETUP_SIZE + 4);
	if (t == NULL || c == NULL || buf == NULL) {
		free(c);
		free(buf);
		if (t != NULL)
			libusb_free_transfer(t);
		return (NULL);
	}
	sem_init(&c->sem, 0, 0);
	libusb_fill_control_setup(buf, 0xC0, 0x05, addr, 0, 4);
	libusb_fill_control_transfer(t, h, buf, ctrl_cb, c, (unsigned)timeout_ms);
	*out_ctx = c;
	*out_buf = buf;
	return (t);
}

static void
run_async(libusb_context *ctx, libusb_device_handle *h, struct mode_result *r,
    int count, int timeout_ms)
{
	int i;

	for (i = 0; i < count; i++) {
		uint16_t addr = k_addrs[i % N_ADDRS];
		struct ctrl_cb_ctx *c = NULL;
		unsigned char *buf = NULL;
		struct libusb_transfer *t;
		uint64_t t0, deadline;
		int rc;

		t = new_ctrl(h, addr, timeout_ms, &c, &buf);
		if (t == NULL) {
			record(r, i, LIBUSB_ERROR_NO_MEM, 0);
			continue;
		}
		t0 = now_us();
		deadline = t0 + (uint64_t)(timeout_ms + 2000) * 1000ULL;
		rc = libusb_submit_transfer(t);
		if (rc != 0) {
			record(r, i, rc, now_us() - t0);
			libusb_free_transfer(t);
			free(buf);
			free(c);
			continue;
		}
		while (!c->done && now_us() < deadline) {
			struct timeval tv = { 0, 100000 };

			(void)libusb_handle_events_timeout(ctx, &tv);
		}
		if (!c->done) {
			/* cancel and give the callback a chance, never free a
			 * transfer that may still be in flight */
			(void)libusb_cancel_transfer(t);
			{
				uint64_t cdl = now_us() + 500000ULL;

				while (!c->done && now_us() < cdl) {
					struct timeval tv = { 0, 50000 };

					(void)libusb_handle_events_timeout(ctx, &tv);
				}
			}
		}
		if (c->done)
			record(r, i, c->status == LIBUSB_TRANSFER_COMPLETED &&
			    ctrl_actual_ok(c->actual) ? 0 :
			    c->status == LIBUSB_TRANSFER_TIMED_OUT ?
			    LIBUSB_ERROR_TIMEOUT : LIBUSB_ERROR_IO, now_us() - t0);
		else {
			record(r, i, LIBUSB_ERROR_TIMEOUT, now_us() - t0);
			r->abandoned++;
			/* t/buf/c are intentionally leaked: the completion may
			 * still arrive after the process moves on. */
			continue;
		}
		libusb_free_transfer(t);
		free(buf);
		free(c);
	}
}

struct evt_thread {
	libusb_context *ctx;
	volatile int stop;
	uint64_t loops;
	uint64_t errors;
};

static void *
evt_main(void *arg)
{
	struct evt_thread *e = arg;

	while (!e->stop) {
		struct timeval tv = { 0, 200000 };
		int rc = libusb_handle_events_timeout(e->ctx, &tv);

		e->loops++;
		if (rc != 0)
			e->errors++;
	}
	return (NULL);
}

static void
run_thread(libusb_context *ctx, libusb_device_handle *h, struct mode_result *r,
    int count, int timeout_ms)
{
	struct evt_thread ev;
	pthread_t th;
	int i;

	memset(&ev, 0, sizeof(ev));
	ev.ctx = ctx;
	if (pthread_create(&th, NULL, evt_main, &ev) != 0) {
		r->error = count;
		return;
	}
	for (i = 0; i < count; i++) {
		uint16_t addr = k_addrs[i % N_ADDRS];
		struct ctrl_cb_ctx *c = NULL;
		unsigned char *buf = NULL;
		struct libusb_transfer *t;
		struct timespec ts;
		uint64_t t0;
		int rc;
		bool done;

		t = new_ctrl(h, addr, timeout_ms, &c, &buf);
		if (t == NULL) {
			record(r, i, LIBUSB_ERROR_NO_MEM, 0);
			continue;
		}
		t0 = now_us();
		rc = libusb_submit_transfer(t);
		if (rc != 0) {
			record(r, i, rc, now_us() - t0);
			libusb_free_transfer(t);
			free(buf);
			free(c);
			continue;
		}
		clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_sec += (timeout_ms + 1000) / 1000;
		if (sem_timedwait(&c->sem, &ts) != 0) {
			/* cancel, then wait a little longer for the callback */
			(void)libusb_cancel_transfer(t);
			clock_gettime(CLOCK_REALTIME, &ts);
			ts.tv_nsec += 500000000L;
			if (ts.tv_nsec >= 1000000000L) {
				ts.tv_sec++;
				ts.tv_nsec -= 1000000000L;
			}
			(void)sem_timedwait(&c->sem, &ts);
		}
		done = c->done != 0;
		if (done)
			record(r, i, c->status == LIBUSB_TRANSFER_COMPLETED &&
			    ctrl_actual_ok(c->actual) ? 0 :
			    c->status == LIBUSB_TRANSFER_TIMED_OUT ?
			    LIBUSB_ERROR_TIMEOUT : LIBUSB_ERROR_IO, now_us() - t0);
		else {
			record(r, i, LIBUSB_ERROR_TIMEOUT, now_us() - t0);
			r->abandoned++;
			continue;	/* leaked on purpose, see run_async */
		}
		sem_destroy(&c->sem);
		libusb_free_transfer(t);
		free(buf);
		free(c);
	}
	ev.stop = 1;
	pthread_join(th, NULL);
	r->evt_loops = ev.loops;
	r->evt_errors = ev.errors;
}

static void
bulk_probe(libusb_context *ctx, libusb_device_handle *h, struct bulk_result *b)
{
	struct ctrl_cb_ctx *c = NULL;
	unsigned char *buf = NULL;
	struct libusb_transfer *t;
	uint64_t t0, deadline;
	int rc;

	memset(b, 0, sizeof(*b));
	t = libusb_alloc_transfer(0);
	c = calloc(1, sizeof(*c));
	buf = calloc(1, BULK_IN_LEN);
	if (t == NULL || c == NULL || buf == NULL) {
		b->rc = LIBUSB_ERROR_NO_MEM;
		goto out;
	}
	sem_init(&c->sem, 0, 0);
	libusb_fill_bulk_transfer(t, h, WIFI_BULK_IN, buf, BULK_IN_LEN, ctrl_cb,
	    c, 1200);
	t0 = now_us();
	deadline = t0 + 3000000ULL;
	rc = libusb_submit_transfer(t);
	if (rc != 0) {
		b->rc = rc;
		goto out;
	}
	while (!c->done && now_us() < deadline) {
		struct timeval tv = { 0, 100000 };

		(void)libusb_handle_events_timeout(ctx, &tv);
	}
	b->done = c->done;
	b->ms = (now_us() - t0) / 1000;
	if (!c->done) {
		b->rc = LIBUSB_ERROR_TIMEOUT;
		(void)libusb_cancel_transfer(t);
		/* leak t/c/buf so a late completion cannot touch freed memory */
		return;
	}
	b->rc = c->status == LIBUSB_TRANSFER_COMPLETED ? 0 :
	    (c->status == LIBUSB_TRANSFER_TIMED_OUT ? LIBUSB_ERROR_TIMEOUT :
	    LIBUSB_ERROR_IO);
	b->actual = c->actual;
	sem_destroy(&c->sem);
out:
	if (t != NULL)
		libusb_free_transfer(t);
	free(c);
	free(buf);
}

static void
reset_probe(libusb_device_handle *h, struct probe_result *pr, int count)
{
	unsigned char buf[4];
	int i, timeouts = 0;
	int rc;

	pr->reset_tried = 1;
	rc = libusb_reset_device(h);
	if (rc != 0) {
		pr->reset_recovered = 0;
		pr->reset_timeouts = -1;
		return;
	}
	msleep(1000);
	for (i = 0; i < count; i++) {
		int r = libusb_control_transfer(h, 0xC0, 0x05,
		    k_addrs[i % N_ADDRS], 0, buf, sizeof(buf), 1000);

		if (r == LIBUSB_ERROR_TIMEOUT)
			timeouts++;
	}
	pr->reset_timeouts = timeouts;
	pr->reset_recovered = timeouts == 0;
}

static int
cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;

	return (x < y ? -1 : x > y ? 1 : 0);
}

static uint64_t
pct(const struct mode_result *r, double p)
{
	uint64_t *v;
	uint64_t out;
	int i;

	if (r->count <= 0)
		return (0);
	v = calloc((size_t)r->count, sizeof(*v));
	if (v == NULL)
		return (0);
	for (i = 0; i < r->count; i++)
		v[i] = r->us[i];
	qsort(v, (size_t)r->count, sizeof(*v), cmp_u64);
	out = v[(int)((double)(r->count - 1) * p)];
	free(v);
	return (out);
}

static void
json_escape(const char *in, char *out, size_t outsz)
{
	size_t o = 0;

	for (; in != NULL && *in != '\0' && o + 6 < outsz; in++) {
		unsigned char c = (unsigned char)*in;

		if (c == '"' || c == '\\') {
			out[o++] = '\\';
			out[o++] = (char)c;
		} else if (c < 0x20) {
			o += (size_t)snprintf(out + o, outsz - o, "\\u%04x", c);
		} else
			out[o++] = (char)c;
	}
	out[o] = '\0';
}

static void
print_mode(const struct mode_result *r)
{
	uint64_t max = 0;
	int i;

	for (i = 0; i < r->count; i++)
		if (r->us[i] > max)
			max = r->us[i];
	printf("{\"name\":\"%s\",\"count\":%d,\"ok\":%d,\"timeout\":%d,"
	    "\"error\":%d,\"abandoned\":%d,\"p50_us\":%" PRIu64 ","
	    "\"p90_us\":%" PRIu64 ",\"p99_us\":%" PRIu64 ",\"max_us\":%" PRIu64
	    ",\"evt_loops\":%" PRIu64 ",\"evt_errors\":%" PRIu64 "}",
	    r->name, r->count, r->ok, r->timeout, r->error, r->abandoned,
	    pct(r, 0.50), pct(r, 0.90), pct(r, 0.99), max, r->evt_loops,
	    r->evt_errors);
}

static int
mode_wanted(const char *only, const char *name)
{
	return (only == NULL || strcmp(only, "all") == 0 ||
	    strcmp(only, name) == 0);
}

int
main(int argc, char **argv)
{
	struct probe_result pr;
	const char *only = "all";
	const char *label = "";
	int count = 200, timeout_ms = 1000;
	int want_bulk = 1, reset_on_fail = 0, no_eject = 0, as_json = 1;
	int single_mode = 0, rc = 0, i;
	libusb_context *ctx = NULL;
	libusb_device_handle *h = NULL;
	struct utsname un;
	const struct libusb_version *lv = NULL;

	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc)
			only = argv[++i];
		else if (strcmp(argv[i], "--count") == 0 && i + 1 < argc)
			count = atoi(argv[++i]);
		else if (strcmp(argv[i], "--timeout-ms") == 0 && i + 1 < argc)
			timeout_ms = atoi(argv[++i]);
		else if (strcmp(argv[i], "--label") == 0 && i + 1 < argc)
			label = argv[++i];
		else if (strcmp(argv[i], "--reset-on-fail") == 0)
			reset_on_fail = 1;
		else if (strcmp(argv[i], "--bulk") == 0)
			want_bulk = 1;
		else if (strcmp(argv[i], "--no-bulk") == 0)
			want_bulk = 0;
		else if (strcmp(argv[i], "--no-eject") == 0)
			no_eject = 1;
		else if (strcmp(argv[i], "--human") == 0)
			as_json = 0;
		else if (strcmp(argv[i], "--json") == 0)
			as_json = 1;
		else if (strcmp(argv[i], "--help") == 0) {
			printf("usage: %s [--mode sync|async|thread|all] [--count N]\n"
			    "       [--timeout-ms N] [--label NAME] [--json|--human]\n"
			    "       [--reset-on-fail] [--no-bulk] [--no-eject]\n",
			    argv[0]);
			return (0);
		} else {
			fprintf(stderr, "usbprobe: unknown argument %s\n", argv[i]);
			return (2);
		}
	}
	if (count <= 0 || count > 100000 || timeout_ms <= 0) {
		fprintf(stderr, "usbprobe: invalid count/timeout\n");
		return (2);
	}
	memset(&pr, 0, sizeof(pr));
	snprintf(pr.label, sizeof(pr.label), "%s", label);
	if (uname(&un) == 0)
		snprintf(pr.uname, sizeof(pr.uname), "%s %s %s", un.sysname,
		    un.release, un.machine);

	rc = libusb_init(&ctx);
	if (rc != 0) {
		snprintf(pr.setup_error, sizeof(pr.setup_error),
		    "libusb_init: %s", libusb_error_name(rc));
		goto out;
	}
	lv = libusb_get_version();

	if (!no_eject) {
		uint64_t t0 = now_us();
		int sent = 0;

		pr.eject_rc = zerocd_switch(ctx, &sent);
		pr.eject_needed = sent;
		pr.eject_ms = (now_us() - t0) / 1000;
	}
	rc = open_wifi(ctx, &h, &pr.dev);
	if (rc != 0) {
		snprintf(pr.setup_error, sizeof(pr.setup_error),
		    "open/claim 0bda:c820 interface %d: %s", WIFI_INTERFACE,
		    libusb_error_name(rc));
		goto out;
	}
	pr.have_dev = 1;

	single_mode = strcmp(only, "all") != 0;
	{
		static const char *names[] = { "sync", "async", "thread" };

		for (i = 0; i < 3; i++) {
			struct mode_result *r = &pr.modes[pr.nmode];

			if (!mode_wanted(only, names[i]))
				continue;
			memset(r, 0, sizeof(*r));
			r->name = names[i];
			r->count = count;
			r->us = calloc((size_t)count, sizeof(uint64_t));
			if (r->us == NULL) {
				snprintf(pr.setup_error, sizeof(pr.setup_error),
				    "out of memory");
				goto out;
			}
			if (strcmp(names[i], "sync") == 0)
				run_sync(h, r, count, timeout_ms);
			else if (strcmp(names[i], "async") == 0)
				run_async(ctx, h, r, count, timeout_ms);
			else
				run_thread(ctx, h, r, count, timeout_ms);
			pr.nmode++;
		}
	}
	if (!single_mode && want_bulk) {
		bulk_probe(ctx, h, &pr.bulk);
		pr.have_bulk = 1;
	}
	if (!single_mode && reset_on_fail) {
		int any = 0;

		for (i = 0; i < pr.nmode; i++)
			if (pr.modes[i].timeout || pr.modes[i].error)
				any = 1;
		if (any)
			reset_probe(h, &pr, 20);
	}
out:
	{
		char esc_label[256], esc_uname[512], esc_err[512];
		int anyfail = 0;

		for (i = 0; i < pr.nmode; i++)
			if (pr.modes[i].timeout || pr.modes[i].error)
				anyfail = 1;
		/* A bulk-IN timeout is expected while the radio is idle and is
		 * not counted as a failure. */
		if (pr.setup_error[0] != '\0')
			anyfail = 1;

		json_escape(pr.label, esc_label, sizeof(esc_label));
		json_escape(pr.uname, esc_uname, sizeof(esc_uname));
		json_escape(pr.setup_error, esc_err, sizeof(esc_err));
		if (as_json) {
			printf("{\"tool\":\"usbprobe\",\"version\":1,\"label\":\"%s\","
			    "\"uname\":\"%s\",\"libusb\":{\"version\":\"%" PRIu32
			    ".%" PRIu32 ".%" PRIu32 ".%" PRIu32 "\",\"api\":\"0x%08x\"},"
			    "\"device\":{\"vidpid\":\"%s\",\"bus\":%d,\"ports\":[",
			    esc_label, esc_uname,
			    lv != NULL ? lv->major : 0, lv != NULL ? lv->minor : 0,
			    lv != NULL ? lv->micro : 0, lv != NULL ? lv->nano : 0,
			    LIBUSB_API_VERSION, pr.have_dev ? pr.dev.vidpid : "",
			    pr.dev.bus);
			for (i = 0; i < pr.dev.nports; i++)
				printf("%s%d", i ? "," : "", pr.dev.ports[i]);
			printf("],\"speed\":%d,\"interface\":%d,\"endpoints\":%d},"
			    "\"eject\":{\"needed\":%d,\"rc\":%d,\"ms\":%" PRIu64 "},"
			    "\"modes\":[", pr.dev.speed, pr.dev.interface,
			    pr.dev.endpoints, pr.eject_needed, pr.eject_rc,
			    pr.eject_ms);
			for (i = 0; i < pr.nmode; i++) {
				if (i)
					printf(",");
				print_mode(&pr.modes[i]);
			}
			printf("],\"bulk\":{\"rc\":%d,\"actual\":%d,\"ms\":%" PRIu64
			    ",\"done\":%d},\"reset\":{\"tried\":%d,\"recovered\":%d,"
			    "\"timeouts\":%d},\"setup_error\":\"%s\"}\n",
			    pr.bulk.rc, pr.bulk.actual, pr.bulk.ms, pr.bulk.done,
			    pr.reset_tried, pr.reset_recovered, pr.reset_timeouts,
			    esc_err);
		} else {
			printf("label=%s uname=%s\n", pr.label, pr.uname);
			if (pr.setup_error[0])
				printf("setup_error=%s\n", pr.setup_error);
			for (i = 0; i < pr.nmode; i++)
				printf("%s: ok=%d timeout=%d error=%d p50=%" PRIu64
				    "us p99=%" PRIu64 "us\n", pr.modes[i].name,
				    pr.modes[i].ok, pr.modes[i].timeout,
				    pr.modes[i].error, pct(&pr.modes[i], 0.5),
				    pct(&pr.modes[i], 0.99));
		}
		if (pr.setup_error[0] != '\0')
			rc = 2;
		else if (anyfail)
			rc = 1;
		else
			rc = 0;
	} 
	if (h != NULL) {
		(void)libusb_release_interface(h, WIFI_INTERFACE);
		libusb_close(h);
	}
	if (ctx != NULL)
		libusb_exit(ctx);
	return (rc);
}
