# Buffered UART upload and live streaming tests

From the repository root, build and run the actual UART sender with fake HAL,
RTOS and recording interfaces:

```sh
cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
  -Itools/uart_upload_test/stubs -Itools/pdm_recording_test/stubs \
  tools/uart_upload_test/test_upload.c -o /tmp/perfect_pop_uart_upload_test
/tmp/perfect_pop_uart_upload_test /tmp/perfect_pop_uart_fixture.bin
```

The test checks completed/manually stopped recordings, a full 30-second upload,
repeated uploads, recording-buffer ownership, UART serialization and callback
filtering, DMA start/timeout/error/abort failures, notification/wait failures,
CRC test vectors, and preservation of the retained samples. Its output fixture
contains the exact packets emitted by the firmware, including simulated faults.

Build/run the live sender tests as well:

```sh
cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
  -Itools/uart_upload_test/stubs -Itools/pdm_recording_test/stubs \
  tools/uart_upload_test/test_live.c -o /tmp/perfect_pop_uart_live_test
/tmp/perfect_pop_uart_live_test /tmp/perfect_pop_live_fixture.bin
```

This simulates a 48 kHz producer and 1.5 Mbaud UART timing. It checks full
30-second streams, small queue reads, manual Stop/final packet drain, stopping
before READY, missing/invalid READY, RX DMA wrap, missing heartbeats, capture
overruns, TX start/timeout, RTOS errors and retry after failures. Live capture
must wait for READY and leave the stored recording untouched. The capture
producer is a fake here; the real DMA/queue are covered by the PDM tests.

Then validate these firmware-generated packets with the Python receiver:

```sh
PP_UART_TEST_FIXTURE=/tmp/perfect_pop_uart_fixture.bin \
  PP_LIVE_TEST_FIXTURE=/tmp/perfect_pop_live_fixture.bin \
  python3 -m unittest discover -s tools/serial_receiver \
    -p 'test_receive_recording.py' -v
```

The independent receiver checks PCM bytes and WAV headers for the valid
transfers and rejects the broken transfers. Its tests also exercise arbitrary
read boundaries, sequence gaps, CRC errors, offsets, size/format validation,
timeouts, retries, passive buffered serial operation, live readiness/heartbeats,
short/empty live WAVs and the live serial CLI. No pyserial package or
physical device is needed for these tests.

Capture-side read leases and Start/Clear rejection are covered by the existing
`tools/pdm_recording_test` tests. Hardware UART throughput, ST-LINK/USB serial
behavior, display coexistence and task stack margin still need board testing.
