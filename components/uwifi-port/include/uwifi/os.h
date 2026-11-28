/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Host OS seam used by the HAL.
 *
 * The POSIX port (components/uwifi-hal/port/posix) is the reference
 * implementation.  An RTOS backend supplies the same operations without
 * changing the HAL.
 */
#ifndef UWIFI_OS_H
#define UWIFI_OS_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum uwifi_log_level {
	UWIFI_LOG_ERROR = 0,
	UWIFI_LOG_WARN = 1,
	UWIFI_LOG_INFO = 2,
	UWIFI_LOG_DEBUG = 3,
};

/*
 * All handles are opaque to the HAL.  Implementations may return the handle
 * directly or a pointer to an internal object; the HAL only stores it.
 */
struct uwifi_os_ops {
	void	*(*alloc)(void *ctx, size_t size);
	void	 (*free)(void *ctx, void *ptr);

	/* Monotonic milliseconds; never goes backwards, no wall-clock jumps. */
	uint64_t (*monotonic_ms)(void *ctx);
	void	 (*sleep_ms)(void *ctx, unsigned int ms);

	/* Recursive or non-recursive is an implementation choice; the HAL only
	 * takes short critical sections. */
	int	 (*mutex_create)(void *ctx, void **out);
	void	 (*mutex_destroy)(void *ctx, void *mutex);
	int	 (*mutex_lock)(void *ctx, void *mutex);
	int	 (*mutex_unlock)(void *ctx, void *mutex);

	int	 (*cond_create)(void *ctx, void **out);
	void	 (*cond_destroy)(void *ctx, void *cond);
	int	 (*cond_wait)(void *ctx, void *cond, void *mutex,
			      unsigned int timeout_ms);
	int	 (*cond_signal)(void *ctx, void *cond);

	/* Severity-filtered line sink.  The HAL never formats secrets. */
	void	 (*log)(void *ctx, int level, const char *fmt, va_list ap);

	void	*ctx;
};

struct uwifi_os {
	const struct uwifi_os_ops	*ops;
	void				*ctx;	/* forwarded as ops->ctx */
};

static inline void *
uwifi_os_alloc(const struct uwifi_os *os, size_t size)
{
	return os->ops->alloc(os->ctx, size);
}

static inline void
uwifi_os_free(const struct uwifi_os *os, void *ptr)
{
	os->ops->free(os->ctx, ptr);
}

static inline uint64_t
uwifi_os_monotonic_ms(const struct uwifi_os *os)
{
	return os->ops->monotonic_ms(os->ctx);
}

#ifdef __cplusplus
}
#endif

#endif /* UWIFI_OS_H */
