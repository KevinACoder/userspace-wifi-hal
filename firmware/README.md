# Firmware

| File | Size | sha256 | License |
|---|---|---|---|
| `rtw8821c_fw.bin` | 139,472 | `2ef409bc418549fcf294061dd0cae1fc22fd9da79b60524950b25de18732f3f0` | Realtek binary redistribution notice, see `REALTEK-LICENCE.txt` |

The binary is the unmodified Realtek RTL8821C firmware.  It is redistributed
under the Realtek terms in `REALTEK-LICENCE.txt`: the copyright notice and
license are reproduced here, and the binary must not be reverse-engineered,
disassembled or modified.

The HAL loads the firmware through the `uwifi_os_ops` firmware lookup; the
file is not compiled into the HAL.
