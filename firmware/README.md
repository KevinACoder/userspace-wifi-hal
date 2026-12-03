# Firmware

| File | Size | sha256 | License |
|---|---|---|---|
| `rtw8821c_fw.bin` | 139,472 | `2ef409bc418549fcf294061dd0cae1fc22fd9da79b60524950b25de18732f3f0` | Realtek binary redistribution notice, see `REALTEK-LICENCE.txt` |
| `rtw8822b_fw.bin` | 161,240 | `a72da690597bfa99d8eb6fc2ab090d18d8ad92ac2befd35db1c9e3662d8d8418` | Realtek binary redistribution notice, see `REALTEK-LICENCE.txt` |

The binaries are the unmodified Realtek RTL8821C and RTL8822B firmware from
linux-firmware (commit `9a80a04181713da7f8187ec928c15160137f3262`).  They are
redistributed under the Realtek terms in `REALTEK-LICENCE.txt`: the copyright
notice and license are reproduced here, and the binaries must not be
reverse-engineered, disassembled or modified.

The HAL loads the selected chip's firmware through the `uwifi_os_ops` firmware
lookup; the file is not compiled into the HAL.
