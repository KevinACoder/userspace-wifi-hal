# uwifi-hal

The chip HAL.

- `drivers/rtw88/`: imported Linux rtw88 driver (dual `GPL-2.0 OR BSD-3-Clause`,
  used as BSD-3), verbatim.
- `linuxkpi/`: imported BSD-3 driver-facing Linux API layer.  The RTOS/CherryUSB
  backend is not imported; this repository supplies a POSIX implementation.
- `port/posix/`: the POSIX implementation of the OS/USB/workqueue/skbuff/
  firmware layer used on Linux and FreeBSD.
- `stack/`: HAL glue that exposes the `uwifi_stack_ops` frame tunnel to the
  adapters and keeps MLME/crypto/rate control out of the HAL.

Status: import and port in progress.
