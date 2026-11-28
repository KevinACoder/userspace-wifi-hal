# uwifi-hald

The userspace daemon that combines the HAL with one stack adapter.

- `--self-test`: chip bring-up only (enumerate, firmware, efuse, PHY/MAC).
- `--radio`: HAL plus the platform adapter (Linux hwsim or FreeBSD genl).
- Logs are line-oriented and contain no keys or credentials.

Status: to be implemented with the HAL port.
