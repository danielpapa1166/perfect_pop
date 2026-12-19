# Buffered audio upload and live streaming, version 1

USART1 uses **1,500,000 baud, 8N1**, without hardware/software flow control.
The PC opens its port and waits for the device to initiate a transfer. For
buffered uploads the PC sends no bytes. For live streams it sends HOST_READY
after preparing the WAV output, then every 500 ms while receiving. Remote
Start/Stop commands and live packet acknowledgements are not implemented.

The device accepts nonempty recordings in COMPLETE or STOPPED state. It holds
a read lease until transmission finishes or fails: Start and Clear return BUSY
during this period. Overrun/error recordings cannot be uploaded. Upload never
erases samples; the same recording can be uploaded repeatedly.

Live capture uses a separate internal RAM queue, preserving stored SDRAM audio.
The UART worker reserves the capture service for the entire transfer; buffered
Start/Clear/upload cannot run concurrently. Live samples cannot be re-uploaded.

## Framing

Every integer is unsigned little endian. Fields are encoded explicitly; no C
structure padding is transmitted.

| Offset | Size | Field |
| --- | --- | --- |
| 0 | 4 | Magic: ASCII `PPAU` |
| 4 | 1 | Protocol version: `1` |
| 5 | 1 | Message type |
| 6 | 2 | Payload size, at most 1028 bytes |
| 8 | 4 | Transfer identifier |
| 12 | 4 | Sequence number |
| 16 | variable | Payload |
| 16 + payload size | 4 | Frame CRC-32 |

CRC-32/ISO-HDLC uses polynomial `0xEDB88320` (reflected), initial register
`0xFFFFFFFF`, and final XOR `0xFFFFFFFF`. It covers bytes from offset 4 through
the end of payload, excluding magic and the CRC itself. It matches Python
`zlib.crc32()`; the check value for `123456789` is `0xCBF43926`.

Device sequence starts at zero and increases for every message in a transfer.
HOST_READY is host-to-device and uses sequence zero independently. Each
accepted Upload/live Start increments the transfer identifier, including retries. The
identifier restarts on device reset; host filenames also include a timestamp.

## Messages

Buffered order: **START → CONFIG → DATA… → END**.
Live order: **START(LIVE) → CONFIG → HOST_READY → capture/DATA… → END**,
with host READY heartbeats during capture/transmission.

**START (type 1):** sequence zero, with either an empty payload (legacy buffered
upload) or a 4-byte flags field. Bit 0 (`0x00000001`) means **LIVE**; flags zero
means buffered. All other bits are reserved and must be zero. The device
currently sends empty START for buffered uploads and flags `1` for live streams.
An old receiver rejects the extended live START; update the Python receiver
along with the firmware. START starts a new transfer. If a
previous transfer is unfinished, the receiver retains it as incomplete and
waits for the new configuration.

**CONFIG (type 2):** sequence one, exactly 28 payload bytes:

| Payload offset | Size | Field |
| --- | --- | --- |
| 0 | 4 | Nominal sampling frequency, Hz |
| 4 | 2 | Sample size, bits (`16`) |
| 6 | 2 | Channel count (`1`) |
| 8 | 4 | Sample count (exact buffered count; maximum live count) |
| 12 | 4 | PCM byte count (`sample count × 2`; maximum in live mode) |
| 16 | 4 | Sample format (`1` = signed 16-bit little-endian PCM) |
| 20 | 4 | Capture reason (`1` = reached limit, `2` = manually stopped, `3` = live) |
| 24 | 4 | Capture overrun count (must be zero) |

The current receiver supports signed 16-bit mono PCM. It obtains the sample
rate and duration from CONFIG and rejects unsupported formats/inconsistent
sizes. Its input-size limit is 64 MiB.
Live CONFIG must use reason `3`; buffered CONFIG must use `1` or `2`.
Live CONFIG describes the limit before capture begins, so its overrun count is
zero. Subsequent capture/queue errors are reported by ABORT and device status.

**DATA (type 3):** a 4-byte byte offset followed by 2–1024 PCM bytes. Offsets
must be contiguous and all chunks must contain complete 16-bit samples. The
last chunk may be shorter. No WAV header is transmitted.

**END (type 4):** exactly 12 payload bytes: final sample count (4), final PCM
byte count (4), and CRC-32 over all PCM bytes in order (4). The whole-recording
CRC excludes message headers, offsets, and frame CRCs.
For live streams, final counts describe the actual audio, which can be below
the CONFIG maximum on manual Stop. The receiver checks the actual sample/byte
counts, CONFIG limit and CRC, then closes the WAV with the actual duration.
A cancelled live handshake may send END with zero samples/bytes and CRC zero.

**ABORT (type 5):** best-effort failure notification. Payload is an error code
(4 bytes) and successfully sent PCM byte count (4 bytes). The receiver rejects
the transfer on any valid ABORT with the current transfer identifier, even if
the sequence has a gap because the failed packet never arrived.

Device error codes: 1 = DMA TX start failure; 2 = TX completion timeout;
3 = UART/DMA error; 4 = aborting TX failed; 5 = RTOS notification/wait failure;
6 = host readiness/heartbeat timeout; 7 = live capture failure (including queue
or DMA overrun). Capture count/state/overruns remain available through
`pdm_live_get_status()` on the target.
An unusable UART may prevent ABORT itself from being sent.
If aborting TX fails, the driver rejects further transmissions until device
reinitialization, so DMA cannot read a staging buffer being reused.

**HOST_READY (type 6, PC → STM32):** empty payload, matching transfer identifier,
sequence zero, standard frame CRC. The receiver sends it only after successful
live CONFIG validation and opening/configuring the WAV output. It repeats
every 500 ms until END/failure. READY for another identifier, malformed CRCs,
and non-live transfers are ignored by the device. Circular RX DMA supports
arbitrary frame boundaries; no byte echo is performed.

The device waits up to 5 seconds after CONFIG transmission for initial READY.
It then starts capture, and stops/aborts if READY is absent for 2 seconds.
The touchscreen Stop button cancels this wait or stops active capture; the
configured 30-second limit also stops capture. On normal Stop/limit, the
remaining queue is sent, including any short final packet, before END.
UART failure, capture overrun, or host timeout stops capture and sends a
best-effort ABORT. Heartbeats detect receiver liveness, not individual packet
delivery. There is no retransmission or newly added frame-drop reporting.

## Receiver and completion semantics

`receive_recording.py` scans for framed messages, checks each CRC and sequence,
and writes audio to a timestamped `*.wav.part` file. Only a valid END with
matching byte/sample counts and whole-recording CRC promotes it to `*.wav`.
The WAV metadata comes from CONFIG. Incomplete files retain the `.part`
suffix; a later upload creates another file and the receiver keeps listening.
The default active-transfer idle timeout is 5 seconds. Waiting for the first
START has no timeout. A mid-transfer connection waits for a new START.

There are **no audio-packet acknowledgements or automatic retransmissions**.
Live HOST_READY provides readiness/liveness only. Device status
COMPLETE / UI text "Sent" means the UART finished transmitting. Only the PC
can confirm that it received and saved a valid WAV. If the receiver was absent,
slow, disconnected, or reports corruption, retain the recording and press
Upload again after restarting/fixing the receiver for buffered recordings.
Failed live audio is not retained and requires a new capture.

At this baud rate, the 30-second/2,880,000-byte recording takes roughly 20
seconds to transfer, depending on scheduling and the serial adapter.
Live payload is 96,000 bytes/s at 48 kHz; 512-sample frames require about
98,250 bytes/s including headers/offsets/CRCs, or 982,500 bit/s at 8N1.
The 16 KiB live queue covers about 171 ms of capture; sustained throughput
must be verified with the actual serial adapter and display running. Old
`send_uart_int16/int32` diagnostic frames retain their previous wire format,
but cannot interleave with an upload. The old byte-echo receive test is removed.
