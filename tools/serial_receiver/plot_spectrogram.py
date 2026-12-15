#!/usr/bin/env python3
"""Plot the spectrogram of a saved 16-bit mono WAV recording."""

import argparse
from pathlib import Path
import wave

import matplotlib.pyplot as plt
from matplotlib import mlab
import numpy as np


def read_wav(path: Path) -> tuple[np.ndarray, int]:
    with wave.open(str(path), "rb") as wav:
        if wav.getcomptype() != "NONE" or wav.getsampwidth() != 2 or wav.getnchannels() != 1:
            raise ValueError("Expected an uncompressed 16-bit mono WAV file")
        sample_rate = wav.getframerate()
        frame_count = wav.getnframes()
        raw = wav.readframes(frame_count)
    if len(raw) != frame_count * 2:
        raise ValueError("WAV data is truncated")
    samples = np.frombuffer(raw, dtype="<i2").astype(np.float64) / 32768.0
    if samples.size < 4:
        raise ValueError("Recording must contain at least four samples")
    return samples, sample_rate


def plot_spectrogram(samples: np.ndarray, sample_rate: int, title: str,
                     fft_size: int, max_frequency: float | None = None):
    fft_size = min(fft_size, samples.size)
    power, frequencies, times = mlab.specgram(
        samples, NFFT=fft_size, Fs=sample_rate, noverlap=fft_size // 2,
        window=np.hanning(fft_size), detrend=mlab.detrend_mean,
        mode="psd", scale_by_freq=True)
    # Clamp zero power so silent recordings produce a finite, quiet plot.
    power_db = 10.0 * np.log10(np.maximum(power, 1e-12))

    figure, axis = plt.subplots(figsize=(12, 5), constrained_layout=True)
    image = axis.pcolormesh(times, frequencies, power_db, shading="auto",
                            cmap="magma", vmin=-120, vmax=0)
    axis.set_title(title)
    axis.set_xlabel("Time (s)")
    axis.set_ylabel("Frequency (Hz)")
    axis.set_xlim(0, samples.size / sample_rate)
    axis.set_ylim(0, min(max_frequency or sample_rate / 2, sample_rate / 2))
    figure.colorbar(image, ax=axis, label="Power spectral density (dB/Hz)")
    return figure


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("wav_file", type=Path, help="WAV file saved by receive_recording.py")
    parser.add_argument("--fft-size", type=int, default=2048,
                        help="Samples per FFT window (default: 2048)")
    parser.add_argument("--max-frequency", type=float,
                        help="Upper frequency shown in Hz (default: Nyquist frequency)")
    parser.add_argument("--output", type=Path,
                        help="Save the plot, e.g. spectrogram.png, instead of opening a window")
    args = parser.parse_args()
    if args.fft_size < 4:
        parser.error("--fft-size must be at least 4")
    if args.max_frequency is not None and (
            not np.isfinite(args.max_frequency) or args.max_frequency <= 0):
        parser.error("--max-frequency must be positive and finite")

    try:
        samples, sample_rate = read_wav(args.wav_file)
        figure = plot_spectrogram(samples, sample_rate, args.wav_file.name,
                                  args.fft_size, args.max_frequency)
        print(f"Loaded {samples.size:,} samples at {sample_rate:,} Hz "
              f"({samples.size / sample_rate:.3f} seconds)")
        if args.output:
            figure.savefig(args.output, dpi=150)
            print(f"Saved {args.output}")
            plt.close(figure)
        else:
            plt.show()
    except (OSError, ValueError, wave.Error) as exc:
        parser.error(str(exc))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
