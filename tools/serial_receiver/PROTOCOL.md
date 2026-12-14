# Buffered audio upload, version 1

This protocol transfers an existing recording. Live streaming and host control
commands are outside this version. USART1 uses **1,500,000 baud, 8N1**, without
hardware/software flow control. The PC must open its port before the user
presses **Upload audio** on the STM32 display. The PC never sends bytes.

The device accepts nonempty recordings in COMPLETE or STOPPED state. It holds
a read lease until transmission finishes or fails: Start and Clear return BUSY
during this period. Overrun/error recordings cannot be uploaded. Upload never
erases samples; the same recording can be uploaded repeatedly.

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

Sequence starts at zero and increases for every message in a transfer. Each
accepted Upload increments the transfer identifier, including retries. The
identifier restarts on device reset; host filenames also include a timestamp.

## Messages

The normal order is **START → CONFIG → DATA… → END**.

**START (type 1):** empty payload, sequence zero. Starts a new transfer. If a
previous transfer is unfinished, the receiver retains it as incomplete and
waits for the new configuration.

**CONFIG (type 2):** sequence one, exactly 28 payload bytes:

| Payload offset | Size | Field |
| --- | --- | --- |
| 0 | 4 | Nominal sampling frequency, Hz |
| 4 | 2 | Sample size, bits (`16`) |
| 6 | 2 | Channel count (`1`) |
| 8 | 4 | Total sample count |
| 12 | 4 | Total PCM byte count (`sample count × 2`) |
| 16 | 4 | Sample format (`1` = signed 16-bit little-endian PCM) |
| 20 | 4 | Capture reason (`1` = reached limit, `2` = manually stopped) |
| 24 | 4 | Capture overrun count (must be zero) |

The current receiver supports signed 16-bit mono PCM. It obtains the sample
rate and duration from CONFIG and rejects unsupported formats/inconsistent
sizes. Its input-size limit is 64 MiB.

**DATA (type 3):** a 4-byte byte offset followed by 2–1024 PCM bytes. Offsets
must be contiguous and all chunks must contain complete 16-bit samples. The
last chunk may be shorter. No WAV header is transmitted.

**END (type 4):** exactly 12 payload bytes: final sample count (4), final PCM
byte count (4), and CRC-32 over all PCM bytes in order (4). The whole-recording
CRC excludes message headers, offsets, and frame CRCs.

**ABORT (type 5):** best-effort failure notification. Payload is an error code
(4 bytes) and successfully sent PCM byte count (4 bytes). The receiver rejects
the transfer on any valid ABORT with the current transfer identifier, even if
the sequence has a gap because the failed packet never arrived.

Device error codes: 1 = DMA TX start failure; 2 = TX completion timeout;
3 = UART/DMA error; 4 = aborting TX failed; 5 = RTOS notification/wait failure.
An unusable UART may prevent ABORT itself from being sent.
If aborting TX fails, the driver rejects further transmissions until device
reinitialization, so DMA cannot read a staging buffer being reused.

## Receiver and completion semantics

`receive_recording.py` scans for framed messages, checks each CRC and sequence,
and writes audio to a timestamped `*.wav.part` file. Only a valid END with
matching byte/sample counts and whole-recording CRC promotes it to `*.wav`.
The WAV metadata comes from CONFIG. Incomplete files retain the `.part`
suffix; a later upload creates another file and the receiver keeps listening.
The default active-transfer idle timeout is 5 seconds. Waiting for the first
START has no timeout. A mid-transfer connection waits for a new START.

There are **no acknowledgements or automatic retransmissions**. Device status
COMPLETE / UI text "Sent" means the UART finished transmitting. Only the PC
can confirm that it received and saved a valid WAV. If the receiver was absent,
slow, disconnected, or reports corruption, retain the recording and press
Upload again after restarting/fixing the receiver.

At this baud rate, the 30-second/2,880,000-byte recording takes roughly 20
seconds to transfer, depending on scheduling and the serial adapter. Old
`send_uart_int16/int32` diagnostic frames retain their previous wire format,
but cannot interleave with an upload. The old byte-echo receive test is removed.
