# Import notes

The imported LinuxKPI-compatible layer keeps its upstream bytes except for
metadata needed by this repository:

- SPDX lines were added to four files that carried their license in prose or
  in a sibling provenance file: `linuxkpi/skbuff/skbuff_pool.h`
  (`Apache-2.0`), `linuxkpi/include/linux/device.h` and
  `linuxkpi/include/linux/sysfs.h` (`BSD-3-Clause`), and
  `linuxkpi/include/ulog.h` (`MIT`).  No code changed.

The RTOS/CherryUSB backend of the LinuxKPI layer is intentionally not
imported; `port/posix` supplies the CMSIS-RTOS2 facade and
`port/posix/usb_libusb.c` supplies the USB backend.

The imported `rtw88` driver is verbatim (see `drivers/rtw88/UPSTREAM`).

## Portability notes

- `linuxkpi/include/linux/types.h`: the legacy `u_int8_t`..`u_int64_t`
  typedefs are guarded with `#ifndef __FreeBSD__`; FreeBSD's `<sys/types.h>`
  already defines them (its `u_int64_t` is `unsigned long`, the imported
  spelling is `u64`/`unsigned long long`), so the FreeBSD cross build needs a
  single owner for the names.
