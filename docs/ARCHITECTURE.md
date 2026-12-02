# Architecture

## Principle

The HAL is one portable C library.  It talks to the outside world through
three seams, and to the wireless stack through one frame-tunnel seam:

```
+--------------------------- userspace ----------------------------+
|  uwifi-hal                                                       |
|    driver core (rtw88, BSD-3)                                    |
|    LinuxKPI-compatible OS layer (BSD-3) + POSIX port             |
|    firmware / efuse / PHY / MAC / TX-RX descriptors / USB        |
|         |  uwifi_stack_ops                                       |
|         +---------------- Linux: mac80211_hwsim medium (GPL dev)  |
|         +---------------- FreeBSD: if_uwifi genl client (BSD-3)  |
+------------------------------------------------------------------+
          | control + MPDUs                    | control + MPDUs
+---------v----------------+       +----------v-------------------+
| Linux kernel             |       | FreeBSD kernel               |
| mac80211 -> wlanX        |       | net80211 -> wlan0            |
| wpa_supplicant, DHCP, IP |       | wpa_supplicant, DHCP, IP     |
+--------------------------+       +------------------------------+
```

The HAL never authenticates, associates, runs the 4-way handshake, encrypts,
or picks a rate.  It carries MPDUs and reports what the hardware did.  The
stack adapter is the only platform-specific part.

## Seams

### `uwifi_os_ops` (`components/uwifi-port/include/uwifi/os.h`)

Memory, monotonic time, sleep, mutex, condition variable and logging.  The
POSIX implementation uses pthreads and `CLOCK_MONOTONIC`; an RTOS backend can
provide the same operations.

### `uwifi_usb_ops` (`components/uwifi-port/include/uwifi/usb.h`)

Device open/close, interface claim, control transfers, synchronous bulk
transfers and an asynchronous bulk-IN ring.  The reference backend is libusb;
the ZeroCD persona switch and endpoint discovery are adapter policy, not part
of the seam.

### `uwifi_stack_ops` / `uwifi_hal_ops` (`components/uwifi-port/include/uwifi/stack.h`)

The frame tunnel.  The HAL calls `tx_frame()` and `scan_hint()`; the adapter
calls `rx_frame()`, `set_channel()` and `tx_status()`.  No crypto key, no
station state machine and no rate decision crosses this boundary.  Both
directions must be safe from more than one thread; callbacks must not sleep.

## Adapters

| Adapter | Platform | Wireless stack | Network stack | License | Role |
|---|---|---|---|---|---|
| `adapters/linux/hwsim` | Linux | kernel mac80211 via `mac80211_hwsim` | kernel | GPL-2.0, dev only | development and reference |
| `kernel/freebsd/if_uwifi` + `adapters/freebsd/genl` | FreeBSD | kernel net80211 | kernel | BSD-3 | product |
| `adapters/freebsd/userspace-net80211` | FreeBSD | userspace net80211 port | kernel via TAP | BSD-3 | laboratory fallback only |

The Linux adapter is GPL because the `mac80211_hwsim` UAPI and the kernel
stack are GPL.  It is isolated in its own directory with its own license and is
never compiled into the BSD-only or FreeBSD targets.  The product image for
RTL8821CU contains no GPL code.

## Data flow

### Linux development path

```
MPDU from mac80211 --genl FRAME--> hwsim medium --> uwifi_stack_ops.tx_frame
    --> rtw88 core --> USB --> air
air --> USB --> rtw88 core --> uwifi_hal_ops.rx_frame
    --> hwsim medium --genl FRAME--> mac80211
```

`iw`, `wpa_supplicant`, DHCP and the kernel IP stack work on the resulting
`wlanX` unchanged.

### FreeBSD product path

```
net80211 --ic_transmit--> if_uwifi --> genl QUEUE --> uwifi-hald
    --> uwifi_stack_ops.tx_frame --> rtw88 core --> USB --> air
air --> USB --> rtw88 core --> uwifi_hal_ops.rx_frame
    --> genl INJECT --> if_uwifi --> ieee80211_input_all --> net80211
```

The bridge enables software ciphers (`WEP`, `TKIP`, `AES-CCM`) so the HAL only
sees plaintext MPDUs.  Rate control is net80211's AMRR; the bridge maps the
selected rate to the HAL's TX descriptor.  There is no TAP device, no
LinuxKPI, and no wireless stack in userspace.

### Monitor (test capability)

A monitor is not a driver interface.  The Linux path keeps the kernel
mac80211 monitor interface and its radiotap header; the FreeBSD path creates a
net80211 monitor vap on the same wlandev, with `if_uwifi` attaching the
radiotap headers so `ieee80211_radiotap_rx()` does not assert.  Both paths
reduce the role to the same HAL seam: pin the radio with
`lkpi80211_drv_config_channel()` and call `lkpi80211_drv_set_monitor()`, which
asks the driver for the accept-other-BSS receive filter.  The chip's receive
filter, the radiotap copy and the delivery stay in the kernel stacks; no new
vif type crosses the HAL API.  Monitor is a bench/test capability, never a
product configuration.

## Build boundaries

- `make bsd-only` builds and tests only the BSD-3 targets.  It must never
  read, compile or link `adapters/linux/`.
- `make linux-hwsim` is the only target that includes the GPL adapter; it is
  for the development bench.
- The HAL and the FreeBSD adapter are portable C11; the only OS-specific code
  is `components/uwifi-hal/port/posix` (Linux and FreeBSD) and the future RTOS
  backend.
- Imported driver code keeps its original SPDX headers.  No local semantic
  edits are allowed in imported files; all integration happens through the
  LinuxKPI-compatible layer and the HAL glue.
