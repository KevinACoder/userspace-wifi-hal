/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * get_random_bytes() for the imported LinuxKPI layer.  The HAL only uses it
 * for non-cryptographic seeds and MAC/sequence randomisation; /dev/urandom is
 * sufficient and available on both Linux and FreeBSD.
 */
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <unistd.h>

void
get_random_bytes(void *buf, size_t len)
{
	uint8_t *p = buf;
	int fd;

	if (len == 0)
		return;
	fd = open("/dev/urandom", O_RDONLY);
	if (fd >= 0) {
		while (len > 0) {
			ssize_t n = read(fd, p, len);

			if (n <= 0)
				break;
			p += n;
			len -= (size_t)n;
		}
		close(fd);
	}
}
