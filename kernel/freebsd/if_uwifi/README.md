# if_uwifi -- FreeBSD net80211 bridge kernel module

`if_uwifi` is a virtual net80211 wlandev that tunnels 802.11 MPDUs to a
userspace daemon over the `uwifi` generic-netlink family.  The daemon owns the
real RTL8821CU through the BSD-3 userspace HAL (`rtw88` + `libusb`); net80211
keeps scan, association, rate control, WPA2 and software crypto.

The module presents one wlandev (`uwifi0`) and one net80211 interface
(`wlan0`).  It is first-party BSD-3-Clause code; `if_rtwn` was used as the
attach/scan/transmit reference but no code was copied.

## Build

The module is built by the image build engine from this directory, using the
same FreeBSD source pin and kernel configuration as the kernel:

```sh
freeipc-bsd/tools/freebsd-mfs/mfs.sh \
    -c freeipc-bsd/profiles/rk3568-itx-test/uwifi-test.conf --modules
```

Equivalent engine settings:

```sh
MFS_MODULES='if_uwifi'
MFS_MODULES_DIR=<repository>/userspace-wifi-hal/kernel/freebsd
MFS_MODULES_OVERRIDE=''
```

The resulting `if_uwifi.ko` is staged into `/boot/modules`.

## Kernel requirements

- `options NETLINK` built in.  The image does not build `netlink.ko`; the
  module needs the generic-netlink family API from the kernel.
- `device wlan`, `device wlan_ccmp` (and the other net80211 cipher modules the
  product profile enables) built in or loaded.
- No `device uwifi` entry: the driver must not be statically linked into the
  kernel, or the module will conflict with it.

The module is deliberately tied to the exact FreeBSD source pin and kernel
configuration it was built against.  Rebuild it whenever the kernel changes;
record its sha256 in the image manifest.

## Load and use

```sh
kldload if_uwifi
sysctl net.wlan.devices            # should list uwifi0
ifconfig wlan0 create wlandev uwifi0
```

The userspace daemon opens the `uwifi` generic-netlink family, joins the
`events` group and sends `ATTACH`; the kernel then logs `uwifi: daemon
attached`.  `ifconfig wlan0 up` starts the net80211 state machine.

Unload requires the daemon to be stopped and the vap to be destroyed first:

```sh
pkill -x uwifi-hald
ifconfig wlan0 destroy
kldunload if_uwifi
```

## Validation

Built as a loadable module against the pinned FreeBSD source and the board
kernel configuration.  On RK3568 with the RTL8821CU: module load/unload/reload
is clean, cold-boot WPA2 association has passed 10/10 boots, and a DHCP plus
20-packet ping data path has passed 2/2 cold boots.  See the module counter
table below for the residual management-frame reaping observed on successful
boots; it is a safety net, not a success metric.

## Counters and debugging

`hw.uwifi.*` sysctls are read-only counters unless noted:

| sysctl | meaning |
|---|---|
| `hw.uwifi.debug` | TX trace level (0=off, 1=data, 2=management) |
| `hw.uwifi.ntx` | frames currently queued for userspace |
| `hw.uwifi.txq_full` | frames refused because the queue was full |
| `hw.uwifi.txdone_ok` | TX completions matched to a queued frame |
| `hw.uwifi.txdone_miss` | TX completions with no matching queue entry |
| `hw.uwifi.tx_reaped` | TX entries completed by the lost-completion reaper |
| `hw.uwifi.tx_reaped_mgmt` | reaped management frames |
| `hw.uwifi.tx_reaped_data` | reaped data frames |
| `hw.uwifi.evt_tx_ok` | TX events handed to the netlink writer |
| `hw.uwifi.evt_tx_fail_len` | TX events dropped for an invalid length |
| `hw.uwifi.evt_tx_fail_begin` | TX events dropped setting up the writer |
| `hw.uwifi.evt_tx_fail_alloc` | TX events dropped copying the frame |
| `hw.uwifi.evt_tx_fail_send` | TX events dropped by the netlink group send |
| `hw.uwifi.evt_other_ok` | non-TX events handed to the netlink writer |
| `hw.uwifi.evt_other_fail` | non-TX events dropped before the netlink send |
| `hw.uwifi.tx_mgmt_auth` | AUTH frames handed to the driver |
| `hw.uwifi.tx_mgmt_assoc` | ASSOC/REASSOC frames handed to the driver |
| `hw.uwifi.tx_mgmt_probe` | probe request frames handed to the driver |
| `hw.uwifi.tx_data` | data frames handed to the driver |
| `hw.uwifi.tx_evt_fail` | frames refused because the TX event could not be sent |

`net.netlink.send_drops` counts netlink messages dropped because a receiver's
socket buffer was full.

## Monitor mode

`ifconfig wlan0 create wlandev uwifi0 wlanmode monitor` creates a net80211
monitor vap on the same wlandev.  The driver attaches the radiotap headers at
attach time (net80211's monitor receive path asserts `ic_rh` when a tap is
open) and fills the per-frame fields on the RX task; the channel comes from
the current net80211 channel.

The monitor receive semantics are not in this module: the chip's receive
filter is the daemon's monitor state, so the kernel side is the same wlandev.
`hw.uwifi.rx_stack` counts the MPDUs handed to net80211.  A wlan vap has two
BPF tap points (the Ethernet one from `ether_ifattach()` and the radiotap one
from `ieee80211_radiotap_vattach()`), so a capture tool must select the
radiotap DLT explicitly: `tcpdump -y IEEE802_11_RADIO -i wlan0`.

## Lifecycle notes

- TX events are refused until the daemon has attached and the radio has been
  started (`START` event sent).  This keeps net80211 from queueing frames into
  a radio that is not running.
- `ic_transmit()` failures leave the mbuf and node reference to net80211;
  `ic_raw_xmit()` failures free only the mbuf.  Both follow the net80211
  transmit contract and the `if_rtwn` pattern.
- TX completion is posted to the net80211 taskqueue (`ic_tq`), not run from the
  generic-netlink taskqueue, because it is not serialised with the state
  machine.
