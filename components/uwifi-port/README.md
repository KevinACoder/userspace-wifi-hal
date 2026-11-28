# uwifi-port

The public seams between the HAL and the host:

- `include/uwifi/os.h`: threads, time, memory, locks, logging.
- `include/uwifi/usb.h`: USB device, control, bulk and async transfer
  primitives.
- `include/uwifi/stack.h`: the HAL/stack frame tunnel (`uwifi_stack_ops` and
  `uwifi_hal_ops`).
- `include/uwifi/types.h`: frame metadata and error codes.

The headers are C11, contain no OS headers beyond the C standard library, and
are the only headers an adapter may include from the HAL.  The contract is
tested by `tests/host/stack_ops/`.
