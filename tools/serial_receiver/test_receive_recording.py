"""Protocol/WAV tests; no serial device or third-party packages are required."""
import contextlib
import io
import os
from pathlib import Path
import struct
import sys
import tempfile
import types
import unittest
from unittest.mock import patch
import wave
import zlib

import receive_recording as upload


def packets(audio=None, transfer_id=7, sample_rate=44100, reason=upload.CAPTURE_STOPPED):
    if audio is None:
        # A sync marker inside audio must not be interpreted as a message.
        audio = struct.pack("<5h", -32768, -1, 0, 1, 32767) + upload.MAGIC
    result = [upload.encode_frame(upload.START, transfer_id, 0)]
    config = upload.CONFIG_PAYLOAD.pack(sample_rate, 16, 1, len(audio) // 2,
                                       len(audio), 1, reason, 0)
    result.append(upload.encode_frame(upload.CONFIG, transfer_id, 1, config))
    sequence = 2
    for offset in range(0, len(audio), 6):
        result.append(upload.encode_frame(upload.DATA, transfer_id, sequence,
                                          struct.pack("<I", offset) + audio[offset:offset + 6]))
        sequence += 1
    result.append(upload.encode_frame(upload.END, transfer_id, sequence,
                                      struct.pack("<III", len(audio) // 2, len(audio), zlib.crc32(audio))))
    return result, audio


class ReceiverTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.path = Path(self.directory.name)
        self.logs = []
        self.receiver = upload.RecordingReceiver(self.path, log=self.logs.append)
        self.decoder = upload.FrameDecoder()

    def tearDown(self):
        self.receiver.fail("test finished")
        self.directory.cleanup()

    def feed(self, data, chunk=17, now=1.0):
        for offset in range(0, len(data), chunk):
            for event in self.decoder.feed(data[offset:offset + chunk]):
                self.receiver.handle(event, now=now)

    def assert_audio(self, expected, sample_rate=44100):
        files = list(self.path.glob("*.wav"))
        self.assertEqual(len(files), 1)
        with wave.open(str(files[0]), "rb") as wav:
            self.assertEqual((wav.getframerate(), wav.getsampwidth(), wav.getnchannels()),
                             (sample_rate, 2, 1))
            self.assertEqual(wav.getnframes(), len(expected) // 2)
            self.assertEqual(wav.readframes(wav.getnframes()), expected)

    def test_fragmentation_noise_and_magic_in_audio(self):
        frames, audio = packets()
        self.feed(b"noise" + b"".join(frames), chunk=1)
        self.assert_audio(audio)
        self.assertEqual(self.receiver.completed_count, 1)
        self.assertFalse(list(self.path.glob("*.part")))

    def test_multiple_uploads_in_one_read(self):
        first, _ = packets(transfer_id=1)
        second, _ = packets(transfer_id=2, reason=upload.CAPTURE_COMPLETE)
        self.feed(b"".join(first + second), chunk=65536)
        self.assertEqual(self.receiver.completed_count, 2)
        self.assertEqual(len(list(self.path.glob("*.wav"))), 2)

    def test_crc_corruption_never_saves_final_wav(self):
        frames, _ = packets()
        corrupt = bytearray(frames[2])
        corrupt[-5] ^= 0x80
        frames[2] = bytes(corrupt)
        self.feed(b"".join(frames))
        self.assertEqual(self.receiver.completed_count, 0)
        self.assertFalse(list(self.path.glob("*.wav")))
        self.assertTrue(list(self.path.glob("*.wav.part")))
        self.assertTrue(any("CRC" in line for line in self.logs))

    def test_sequence_gap(self):
        frames, _ = packets()
        del frames[2]
        self.feed(b"".join(frames))
        self.assertEqual(self.receiver.completed_count, 0)
        self.assertTrue(any("sequence" in line for line in self.logs))

    def test_wrong_offset(self):
        frames, audio = packets()
        frames[2] = upload.encode_frame(upload.DATA, 7, 2, struct.pack("<I", 2) + audio[:6])
        self.feed(b"".join(frames))
        self.assertFalse(list(self.path.glob("*.wav")))
        self.assertTrue(any("offset" in line for line in self.logs))

    def test_wrong_final_crc(self):
        frames, audio = packets()
        sequence = upload.HEADER.unpack_from(frames[-1])[5]
        frames[-1] = upload.encode_frame(upload.END, 7, sequence,
                                         struct.pack("<III", len(audio) // 2, len(audio), 123))
        self.feed(b"".join(frames))
        self.assertEqual(self.receiver.completed_count, 0)
        self.assertTrue(any("Whole-recording CRC" in line for line in self.logs))

    def test_truncated_recording_and_wrong_count(self):
        frames, _ = packets()
        self.feed(b"".join(frames[:2]))
        self.receiver.handle(upload.Frame(upload.END, 7, 2, struct.pack("<III", 7, 14, 0)))
        self.assertEqual(self.receiver.completed_count, 0)
        self.assertFalse(list(self.path.glob("*.wav")))

    def test_timeout_and_retry(self):
        frames, audio = packets()
        self.feed(b"".join(frames[:-1]), now=1.0)
        self.assertTrue(self.receiver.poll_timeout(now=7.0))
        self.decoder.reset()
        self.assertFalse(list(self.path.glob("*.wav")))
        self.feed(b"".join(frames), now=8.0)
        self.assert_audio(audio)

    def test_new_start_replaces_incomplete_transfer(self):
        first, _ = packets(transfer_id=1)
        second, audio = packets(transfer_id=2)
        self.feed(b"".join(first[:3] + second))
        self.assert_audio(audio)
        self.assertTrue(any("another START" in line for line in self.logs))

    def test_abort(self):
        frames, _ = packets()
        self.feed(b"".join(frames[:3]) + upload.encode_frame(
            upload.ABORT, 7, 99, struct.pack("<II", 2, 6)))
        self.assertEqual(self.receiver.completed_count, 0)
        self.assertTrue(any("aborted" in line for line in self.logs))

    def test_metadata_rejects_bad_formats_sizes_and_error_recordings(self):
        valid = [48000, 16, 1, 10, 20, 1, upload.CAPTURE_COMPLETE, 0]
        for position, value in [(0, 0), (1, 32), (2, 2), (3, 0), (4, 21),
                                (4, upload.MAX_RECORDING_BYTES + 2), (5, 0), (6, 99), (7, 1)]:
            fields = valid.copy()
            fields[position] = value
            with self.subTest(position=position, value=value), self.assertRaises(ValueError):
                upload.RecordingConfig.parse(upload.CONFIG_PAYLOAD.pack(*fields))

    def test_bounded_decoder_and_partial_magic(self):
        self.assertEqual(list(self.decoder.feed(b"junk" * 10000 + b"PPA")), [])
        self.assertLessEqual(len(self.decoder.buffer), 3)
        frame = upload.encode_frame(upload.START, 10, 0)
        decoded = list(self.decoder.feed(frame[3:]))
        self.assertEqual(decoded, [upload.Frame(upload.START, 10, 0, b"")])
        bad = upload.HEADER.pack(upload.MAGIC, 1, upload.DATA, 65535, 10, 1)
        self.assertTrue(any(isinstance(event, upload.DecodeError) for event in self.decoder.feed(bad)))

    def test_cli_is_passive_and_once_saves_wav(self):
        frames, audio = packets()
        incoming = bytearray(b"".join(frames))

        class FakeSerial:
            def __init__(self, port, baud, timeout):
                self.port, self.baud, self.timeout = port, baud, timeout

            def __enter__(self): return self
            def __exit__(self, *args): return False
            @property
            def in_waiting(self): return len(incoming)
            def read(self, size):
                if not incoming:
                    raise AssertionError("Receiver failed to finish a complete transfer")
                result = bytes(incoming[:size])
                del incoming[:size]
                return result
            def write(self, data):
                raise AssertionError("The passive PC must not transmit")

        serial_module = types.SimpleNamespace(Serial=FakeSerial, SerialException=OSError)
        with patch.dict(sys.modules, {"serial": serial_module}), patch.object(sys, "argv", [
            "receive_recording.py", "--port", "FAKE", "--once", "--output-dir", str(self.path)
        ]), contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(upload.main(), 0)
        self.assert_audio(audio)

    @unittest.skipUnless(os.environ.get("PP_UART_TEST_FIXTURE"), "Firmware fixture not supplied")
    def test_actual_firmware_frames_to_wav(self):
        fixture = Path(os.environ["PP_UART_TEST_FIXTURE"]).read_bytes()
        self.feed(fixture, chunk=4096)
        self.receiver.poll_timeout(now=7.0)  # Final simulated fatal UART failure has no END.
        self.assertEqual(self.receiver.completed_count, 4)
        counts = []
        for path in self.path.glob("*.wav"):
            with wave.open(str(path), "rb") as wav:
                self.assertEqual((wav.getframerate(), wav.getsampwidth(), wav.getnchannels()),
                                 (48000, 2, 1))
                count = wav.getnframes()
                actual = wav.readframes(count)
                expected = b"".join(struct.pack("<h", index % 65536 - 32768)
                                    for index in range(count))
                self.assertEqual(actual, expected)
                counts.append(count)
        self.assertEqual(sorted(counts), [1025, 1025, 1025, 1440000])


if __name__ == "__main__":
    unittest.main()
