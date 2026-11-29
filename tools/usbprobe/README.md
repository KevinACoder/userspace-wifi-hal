# usbprobe

A standalone vendor-request probe for the RTL8821CU (`0bda:c820`).  It opens
the adapter through libusb, issues a fixed number of register reads and
reports how many of them timed out.  The point is to exercise the USB stack
(the driver, libusb backend and controller) without the HAL, the firmware
download or the 802.11 stack, so a USB-side failure can be measured on its
own.

The adapter may enumerate first as a ZeroCD mass-storage device
(`0bda:1a2b`).  The tool performs the same SCSI START/STOP UNIT persona switch
the HAL does and then claims interface 2.

## Build

```sh
# native build against the system libusb
./build.sh host

# static Linux/arm64 (needs a cross-built libusb prefix)
LINUX_CC=aarch64-linux-gnu-gcc \
LINUX_LIBUSB_PREFIX=/path/to/aarch64/libusb \
./build.sh linux-aarch64

# static FreeBSD/arm64 (cross clang + FreeBSD sysroot)
FREEBSD_SYSROOT=/path/to/freebsd/install \
FREEBSD_CC=/usr/lib/llvm-20/bin/clang \
./build.sh freebsd-aarch64
```

Outputs go to `<repo>/build/usbprobe/`.

## Usage

```sh
usbprobe --json --mode all --count 200 --timeout-ms 1000 --label coldboot
```

`--mode` selects one submit shape, or `all` for the three of them in order:

| mode | submit path |
|---|---|
| `sync` | `libusb_control_transfer()` in the calling thread |
| `async` | submit + `libusb_handle_events_timeout()` in the calling thread |
| `thread` | submit + a dedicated event thread + semaphore wait |

The three shapes separate "the stack never completes the transfer" from
"the userspace event loop is not pumping completions".  Every mode issues
`count` reads of `bmRequestType=0xC0 bRequest=0x05 wIndex=0 len=4` over the
address list `{0x0005, 0x0020, 0x007c, 0x00f5, 0x1080}`, and records the
per-transfer duration percentiles.

A final bulk-IN request on endpoint `0x84` is attempted when running
`--mode all`; a timeout there is expected while the radio is idle and is not
counted as a failure.

## JSON

One line on stdout, for example:

```json
{"tool":"usbprobe","version":1,"label":"coldboot","uname":"FreeBSD 16.0 ...",
 "libusb":{"version":"1.0.26.11724","api":"0x0100010a"},
 "device":{"vidpid":"0bda:c820","bus":0,"ports":[2],"speed":4,"interface":2,"endpoints":5},
 "eject":{"needed":true,"rc":0,"ms":2310},
 "modes":[{"name":"sync","count":200,"ok":200,"timeout":0,"error":0,
           "abandoned":0,"p50_us":690,"p90_us":810,"p99_us":1050,"max_us":2300,
           "evt_loops":0,"evt_errors":0}],
 "bulk":{"rc":-7,"actual":0,"ms":1200,"done":1},
 "reset":{"tried":0,"recovered":0,"timeouts":0},
 "setup_error":""}
```

Exit codes: `0` all requested modes clean, `1` at least one transfer timed
out or failed, `2` the device could not be opened or claimed.

`--reset-on-fail` adds a `libusb_reset_device()` plus 20 follow-up reads when
a mode reported timeouts, so the caller can tell a persistent port state from
a transient one.

## Licence

BSD-3-Clause.  libusb is linked as a build dependency only.
