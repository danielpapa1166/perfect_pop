#!/usr/bin/env python3
"""Receive device-initiated buffered uploads/live streams and save WAV files."""

import argparse
from dataclasses import dataclass
from datetime import datetime
from pathlib import Path
import struct
import sys
import time
from typing import BinaryIO, Callable
import wave
import zlib

MAGIC = b"PPAU"
VERSION = 1
START, CONFIG, DATA, END, ABORT, HOST_READY = range(1, 7)
START_FLAG_LIVE = 1
READY_INTERVAL = 0.5
HEADER = struct.Struct("<4sBBHII")
CONFIG_PAYLOAD = struct.Struct("<IHHIIIII")
MAX_PAYLOAD = 1028
MAX_RECORDING_BYTES = 64 * 1024 * 1024
PCM_S16LE = 1
CAPTURE_COMPLETE, CAPTURE_STOPPED, CAPTURE_LIVE = 1, 2, 3


@dataclass(frozen=True)
class Frame:
    kind: int
    transfer_id: int
    sequence: int
    payload: bytes


@dataclass(frozen=True)
class DecodeError:
    message: str


def encode_frame(kind: int, transfer_id: int, sequence: int, payload: bytes = b"") -> bytes:
    """Protocol encoder used by host tests and offline fixtures."""
    if len(payload) > MAX_PAYLOAD:
        raise ValueError("Payload exceeds protocol limit")
    header = HEADER.pack(MAGIC, VERSION, kind, len(payload), transfer_id, sequence)
    body = header[4:] + payload
    return MAGIC + body + struct.pack("<I", zlib.crc32(body))


class FrameDecoder:
    """Bounded frame parser accepting arbitrary serial-read boundaries."""

    def __init__(self):
        self.buffer = bytearray()

    def reset(self):
        self.buffer.clear()

    def feed(self, data: bytes):
        self.buffer.extend(data)
        while True:
            position = self.buffer.find(MAGIC)
            if position < 0:
                del self.buffer[:max(0, len(self.buffer) - len(MAGIC) + 1)]
                return
            del self.buffer[:position]
            if len(self.buffer) < HEADER.size:
                return
            _, version, kind, length, transfer_id, sequence = HEADER.unpack_from(self.buffer)
            if version != VERSION or kind not in (START, CONFIG, DATA, END, ABORT, HOST_READY) or length > MAX_PAYLOAD:
                del self.buffer[:1]
                yield DecodeError("Invalid frame header")
                continue
            frame_size = HEADER.size + length + 4
            if len(self.buffer) < frame_size:
                return
            expected_crc, = struct.unpack_from("<I", self.buffer, frame_size - 4)
            if zlib.crc32(self.buffer[4:frame_size - 4]) != expected_crc:
                del self.buffer[:1]
                yield DecodeError("Frame CRC mismatch")
                continue
            payload = bytes(self.buffer[HEADER.size:frame_size - 4])
            del self.buffer[:frame_size]
            yield Frame(kind, transfer_id, sequence, payload)


@dataclass(frozen=True)
class RecordingConfig:
    sample_rate: int
    sample_bits: int
    channels: int
    sample_count: int
    byte_count: int
    sample_format: int
    capture_reason: int
    overrun_count: int

    @classmethod
    def parse(cls, payload: bytes, live: bool = False):
        if len(payload) != CONFIG_PAYLOAD.size:
            raise ValueError("Invalid CONFIG size")
        config = cls(*CONFIG_PAYLOAD.unpack(payload))
        if not 1 <= config.sample_rate <= 384000:
            raise ValueError("Invalid sample rate")
        if (config.sample_bits, config.channels, config.sample_format) != (16, 1, PCM_S16LE):
            raise ValueError("Unsupported audio format (expected signed 16-bit mono PCM)")
        if not 0 < config.byte_count <= MAX_RECORDING_BYTES:
            raise ValueError("Invalid recording size")
        if config.sample_count * 2 != config.byte_count:
            raise ValueError("Sample and byte counts disagree")
        reasons = (CAPTURE_LIVE,) if live else (CAPTURE_COMPLETE, CAPTURE_STOPPED)
        if config.capture_reason not in reasons or config.overrun_count:
            raise ValueError("Recording did not complete/stop without overruns")
        return config


@dataclass
class Transfer:
    transfer_id: int
    next_sequence: int
    last_activity: float
    live: bool = False
    last_ready: float | None = None
    config: RecordingConfig | None = None
    received_bytes: int = 0
    audio_crc: int = 0
    wav: wave.Wave_write | None = None
    raw_file: BinaryIO | None = None
    temporary_path: Path | None = None
    final_path: Path | None = None


class RecordingReceiver:
    def __init__(self, output_dir: Path, timeout: float = 5.0,
                 log: Callable[[str], None] = print,
                 send_ready: Callable[[bytes], None] | None = None):
        self.output_dir = Path(output_dir)
        self.timeout = timeout
        self.log = log
        self.transfer: Transfer | None = None
        self.completed_count = 0
        self.send_ready = send_ready

    def poll_ready(self, now: float | None = None):
        """Only a live receiver with an open WAV file advertises readiness."""
        now = time.monotonic() if now is None else now
        transfer = self.transfer
        if (self.send_ready and transfer and transfer.live and transfer.wav and
                (transfer.last_ready is None or now - transfer.last_ready >= READY_INTERVAL)):
            self.send_ready(encode_frame(HOST_READY, transfer.transfer_id, 0))
            transfer.last_ready = now

    @staticmethod
    def _close_files(transfer: Transfer):
        try:
            if transfer.wav is not None:
                transfer.wav.close()
        finally:
            if transfer.raw_file is not None:
                transfer.raw_file.close()

    def fail(self, reason: str):
        transfer, self.transfer = self.transfer, None
        if transfer is None:
            return
        self._close_files(transfer)
        suffix = f"; retained {transfer.temporary_path}" if transfer.temporary_path else ""
        self.log(f"Transfer {transfer.transfer_id} incomplete: {reason}{suffix}")

    def poll_timeout(self, now: float | None = None) -> bool:
        now = time.monotonic() if now is None else now
        if self.transfer and now - self.transfer.last_activity >= self.timeout:
            self.fail("timed out waiting for the next message / END")
            return True
        return False

    def handle(self, event: Frame | DecodeError, now: float | None = None):
        now = time.monotonic() if now is None else now
        if isinstance(event, DecodeError):
            self.fail(event.message)
            return
        if event.kind == START:
            self.fail("another START arrived before END")
            if event.sequence != 0 or len(event.payload) not in (0, 4):
                self.log("Ignored malformed START")
                return
            flags = struct.unpack("<I", event.payload)[0] if event.payload else 0
            if flags & ~START_FLAG_LIVE:
                self.log("Ignored START with unsupported flags")
                return
            self.transfer = Transfer(event.transfer_id, 1, now, live=bool(flags & START_FLAG_LIVE))
            self.log(f"Transfer {event.transfer_id} started ({'live' if flags & START_FLAG_LIVE else 'buffered'})")
            return
        transfer = self.transfer
        if transfer is None:
            return  # Mid-transfer connection/noise: wait for a fresh START.
        if event.transfer_id != transfer.transfer_id:
            self.fail("transfer identifier changed")
            return
        if event.kind == ABORT:
            code = struct.unpack_from("<I", event.payload)[0] if len(event.payload) == 8 else "unknown"
            self.fail(f"device aborted upload (error {code})")
            return
        if event.sequence != transfer.next_sequence:
            self.fail(f"expected sequence {transfer.next_sequence}, received {event.sequence}")
            return
        transfer.next_sequence += 1
        transfer.last_activity = now
        try:
            if event.kind == CONFIG:
                if transfer.config is not None or event.sequence != 1:
                    raise ValueError("Unexpected CONFIG")
                config = RecordingConfig.parse(event.payload, transfer.live)
                transfer.config = config
                self.output_dir.mkdir(parents=True, exist_ok=True)
                stamp = datetime.now().astimezone().strftime("%Y%m%d_%H%M%S_%f")
                prefix = "live" if transfer.live else "recording"
                transfer.final_path = self.output_dir / f"{prefix}_{stamp}_{transfer.transfer_id}.wav"
                transfer.temporary_path = transfer.final_path.with_suffix(".wav.part")
                transfer.raw_file = transfer.temporary_path.open("xb")
                transfer.wav = wave.open(transfer.raw_file, "wb")
                transfer.wav.setnchannels(config.channels)
                transfer.wav.setsampwidth(config.sample_bits // 8)
                transfer.wav.setframerate(config.sample_rate)
                transfer.wav.setnframes(config.sample_count)
                reason = ("live, maximum length" if transfer.live else
                          "complete" if config.capture_reason == CAPTURE_COMPLETE else "manually stopped")
                self.log(f"Receiving {config.sample_count} samples at {config.sample_rate} Hz, "
                         f"{config.sample_bits}-bit mono ({reason})")
                self.poll_ready(now)
            elif event.kind == DATA:
                if transfer.config is None or transfer.wav is None or len(event.payload) < 6:
                    raise ValueError("DATA before CONFIG or empty DATA")
                offset, = struct.unpack_from("<I", event.payload)
                audio = event.payload[4:]
                if offset != transfer.received_bytes or len(audio) % 2:
                    raise ValueError("Invalid sample offset/alignment")
                if offset + len(audio) > transfer.config.byte_count:
                    raise ValueError("Received more audio than announced")
                transfer.wav.writeframesraw(audio)
                transfer.received_bytes += len(audio)
                transfer.audio_crc = zlib.crc32(audio, transfer.audio_crc)
            elif event.kind == END:
                if transfer.config is None or transfer.wav is None or len(event.payload) != 12:
                    raise ValueError("END before CONFIG or invalid END")
                samples, size, crc = struct.unpack("<III", event.payload)
                config = transfer.config
                expected_size = samples * 2 if transfer.live else config.byte_count
                if (size != expected_size or size != transfer.received_bytes or
                        samples > config.sample_count or
                        (not transfer.live and samples != config.sample_count)):
                    raise ValueError("Incomplete recording / final sample count mismatch")
                if crc != transfer.audio_crc:
                    raise ValueError("Whole-recording CRC mismatch")
                self._close_files(transfer)
                self.transfer = None
                transfer.temporary_path.rename(transfer.final_path)
                self.completed_count += 1
                self.log(f"Saved {transfer.final_path} ({samples / config.sample_rate:.3f} seconds)")
            else:
                raise ValueError("Unexpected message from device")
        except ValueError as exc:
            self.fail(str(exc))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", default="/dev/ttyACM0")
    parser.add_argument("--baud", type=int, default=1500000)
    parser.add_argument("--output-dir", type=Path, default=Path("captures"))
    parser.add_argument("--timeout", type=float, default=5.0, help="Active-transfer idle timeout, seconds")
    parser.add_argument("--once", action="store_true", help="Exit after one successful recording")
    args = parser.parse_args()
    if args.timeout <= 0 or args.baud <= 0:
        parser.error("--timeout and --baud must be positive")
    try:
        import serial
    except ImportError:
        print("Install pyserial: python3 -m pip install pyserial", file=sys.stderr)
        return 1

    decoder = FrameDecoder()
    receiver = RecordingReceiver(args.output_dir, args.timeout)
    try:
        with serial.Serial(args.port, args.baud, timeout=0.25, write_timeout=1.0) as port:
            def send_ready(frame):
                if port.write(frame) != len(frame):
                    raise OSError("Incomplete host READY write")
            receiver.send_ready = send_ready
            print(f"Waiting on {args.port} at {args.baud} baud; press Upload or start Live streaming on the device.")
            while True:
                data = port.read(min(4096, max(1, port.in_waiting)))
                for event in decoder.feed(data):
                    receiver.handle(event)
                    if args.once and receiver.completed_count:
                        return 0
                if receiver.poll_timeout():
                    decoder.reset()
                receiver.poll_ready()
    except (serial.SerialException, OSError, ValueError, wave.Error) as exc:
        print(f"Receiver error: {exc}", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        print("\nStopped.")
    finally:
        try:
            receiver.fail("receiver stopped before END")
        except (OSError, wave.Error) as exc:
            print(f"Could not finalize the partial file: {exc}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
