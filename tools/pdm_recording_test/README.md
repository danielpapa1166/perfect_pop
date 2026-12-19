Run from the repository root:

```sh
cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
  -Itools/pdm_recording_test/stubs \
  tools/pdm_recording_test/test_recording.c \
  -o /tmp/perfect_pop_pdm_recording_test
/tmp/perfect_pop_pdm_recording_test
```

This compiles the actual capture task against minimal HAL/RTOS stubs. It checks
the complete 30-second recording, sample ordering, stopping at capacity, missed
DMA events, DMA reusing a half during/before copying, hardware overruns, and
startup/stop/wait/DMA errors. It also tests waiting for an explicit Start,
manual Stop, restarting, physical clearing of the entire buffer, command
serialization, context/readiness checks, notification failures, status IRQ-mask
preservation, and Stop racing with automatic completion.
It also verifies that upload read leases accept COMPLETE/STOPPED recordings,
reject error recordings, and prevent Start/Clear until the lease is released.
Live cases cover the full 30-second limit with ordered PCM across queue wrap,
manual Stop, queue overflow, DMA start/error/stop failure and stop retry. They
check reservation ownership and preservation of the entire stored SDRAM buffer.

It cannot validate physical SDRAM, MCU scheduling, or touchscreen rendering.
