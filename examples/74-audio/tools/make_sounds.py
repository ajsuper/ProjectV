#!/usr/bin/env python3
"""Makes assets/*.ogg (all but chill_lofi) from Freesound recordings, all CC0 (SOURCES.md).

    make_sounds.py <recordings> <out>      needs ffmpeg, numpy, scipy

<recordings> holds each one's Freesound preview (the -hq.ogg) as <id>.ogg; those missing are fetched.
A hit is a contact, a body and a low thump, which is what gives it weight. Every clip of a set is as loud as the
others, measured as the ear weighs it (K-weighting, the loudest 100 ms), not by its peak.
"""
import os, subprocess, sys, urllib.request
import numpy as np
from scipy.signal import butter, resample_poly, sosfilt, sosfiltfilt

SR = 48000
RECORDINGS = {785479: 16771019, 565716: 1971023, 813622: 16752880, 465299: 5993580, 179365: 544580, 265580: 1042839,
              418861: 5865517, 522099: 11537497, 567249: 7108319, 336023: 4054883, 66780: 242154, 66772: 242154,
              443293: 5701973, 803551: 14398363, 723568: 15336673, 577455: 4996003, 343164: 6001460}
source, out = sys.argv[1], sys.argv[2]
cache = {}


def recording(i):
    if i not in cache:
        path = os.path.join(source, f"{i}.ogg")
        if not os.path.exists(path):
            url = f"https://cdn.freesound.org/previews/{i // 1000}/{i}_{RECORDINGS[i]}-hq.ogg"
            with urllib.request.urlopen(urllib.request.Request(url, headers={"User-Agent": "Mozilla/5.0"})) as r:
                data = r.read()
            with open(path, "wb") as f:
                f.write(data)
        raw = subprocess.run(["ffmpeg", "-loglevel", "error", "-i", path, "-ac", "1", "-ar", str(SR), "-f", "f32le", "-"],
                             check=True, capture_output=True).stdout
        cache[i] = np.frombuffer(raw, np.float32).astype(float)
    return cache[i]


def band(x, low=None, high=None):
    if low: x = sosfiltfilt(butter(2, low, "high", fs=SR, output="sos"), x)
    if high: x = sosfiltfilt(butter(2, high, "low", fs=SR, output="sos"), x)
    return x


def closer(x, hz, db):
    """More of what is above `hz`: a step recorded from standing height, heard as from nearer the floor."""
    return x + (10 ** (db / 20) - 1) * band(x, low=hz)


def cut(i, at, seconds, pitch=1.0, fade=0.4):
    """One event: from just before its onset, faded out over its last part, played `pitch` times as fast."""
    x = recording(i)
    start = max(0, int((at - 0.004) * SR))
    x = x[start:start + int(seconds * SR * pitch)].copy()
    if pitch != 1.0: x = resample_poly(x, 100, int(round(100 * pitch)))
    n, f = int(0.002 * SR), int(len(x) * fade)
    x[:n] *= np.linspace(0, 1, n)
    x[-f:] *= 0.5 + 0.5 * np.cos(np.linspace(0, np.pi, f))
    return x


def loudness(x):
    """dB, the loudest 100 ms after BS.1770's K-weighting."""
    y = sosfilt([[1.53512485958697, -2.69169618940638, 1.19839281085285, 1, -1.69065929318241, 0.73248077421585],
                 [1, -2, 1, 1, -1.99004745483398, 0.99007225036621]], np.concatenate([x, np.zeros(4800)]))
    power = np.convolve(y * y, np.ones(4800) / 4800)
    return 10 * np.log10(power.max() + 1e-12)


def at_level(x, db): return x * 10 ** ((db - loudness(x)) / 20)


def thump(hz, seconds):
    """The low layer: a tone that falls a little and dies away."""
    t = np.arange(int(seconds * 4 * SR)) / SR
    x = np.sin(2 * np.pi * (hz * t + 0.35 * hz * 0.03 * (1 - np.exp(-t / 0.03)))) * np.exp(-t / seconds)
    x *= np.minimum(1, t / 0.003)
    x[-960:] *= np.linspace(1, 0, 960)
    return x


def mix(*layers):
    """(clip, dB, seconds late), ..."""
    x = np.zeros(max(len(c) + int(late * SR) for c, _, late in layers))
    for clip, db, late in layers:
        start = int(late * SR)
        x[start:start + len(clip)] += at_level(clip, db)
    return x


def save(name, x, db):
    x = at_level(band(x, low=35), db)
    # Peaks far over the rest round off, as they would on tape, so a clip can be loud without clipping.
    knee, top = 0.5, 0.89
    over = np.abs(x) > knee
    x[over] = np.sign(x[over]) * (knee + (top - knee) * np.tanh((np.abs(x[over]) - knee) / (top - knee)))
    subprocess.run(["ffmpeg", "-loglevel", "error", "-y", "-f", "f32le", "-ar", str(SR), "-ac", "1", "-i", "-",
                    "-c:a", "libvorbis", "-q:a", "6", os.path.join(out, name + ".ogg")], input=x.astype(np.float32).tobytes(), check=True)


def main():
    os.makedirs(out, exist_ok=True)
    # Steps, heel and toe as walked.
    for n, at in enumerate([1.49, 2.06, 3.27, 5.11, 5.71, 7.54, 8.18, 8.77], 1):
        save(f"wood_step_{n:02}", closer(band(cut(565716, at, 0.42), low=60), 900, 12), -21)
    for n, (i, at) in enumerate([(813622, 0.03), (813622, 1.04), (813622, 2.21), (813622, 3.46), (465299, 2.53), (465299, 3.38),
                                 (465299, 5.03), (465299, 7.57)], 1):
        save(f"stone_step_{n:02}", closer(band(cut(i, at, 0.34), low=60, high=9000), 1500, 7), -21)

    for n, (contact, body, hz) in enumerate([
            (cut(803551, 0.74, 0.25), cut(577455, 0.12, 0.45), 105), (cut(723568, 0.04, 0.22), cut(803551, 0.74, 0.28, 0.85), 95),
            (cut(577455, 0.65, 0.40), cut(803551, 0.74, 0.28, 1.1), 110), (cut(723568, 0.45, 0.15), cut(343164, 1.34, 0.45), 100),
            (cut(803551, 0.74, 0.25, 0.92), cut(343164, 0.97, 0.40), 90), (cut(577455, 0.12, 0.42, 0.9), cut(723568, 0.04, 0.2, 0.85), 98)], 1):
        save(f"wood_hit_{n:02}", mix((band(contact, high=7000), -4, 0), (band(body, high=3500), -3, 0), (thump(hz, 0.05), -6, 0)), -18)

    for n, (contact, body, hz) in enumerate([
            (cut(265580, 2.33, 0.18), cut(418861, 0.00, 0.22), 85), (cut(265580, 7.80, 0.29), cut(418861, 0.57, 0.15), 78),
            (cut(265580, 9.51, 0.20), cut(418861, 1.28, 0.16), 90), (cut(265580, 13.07, 0.25), cut(418861, 0.00, 0.22, 0.9), 80),
            (cut(179365, 5.97, 0.18), cut(418861, 0.57, 0.15, 0.88), 88), (cut(179365, 1.72, 0.12), cut(265580, 2.33, 0.18, 0.85), 82)], 1):
        save(f"brick_hit_{n:02}", mix((band(contact, high=6500), -5, 0), (band(body, high=3000), -3, 0), (thump(hz, 0.045), -5, 0)), -18)

    for n, (crack, splinters, hz) in enumerate([
            (cut(443293, 0.00, 0.50), cut(66772, 0.05, 0.95), 80), (cut(66780, 0.01, 0.75), cut(343164, 1.34, 0.70), 74),
            (cut(66772, 0.05, 0.95), cut(66780, 0.01, 0.75, 0.9), 86), (cut(443293, 0.00, 0.50, 0.88), cut(577455, 0.12, 0.90), 78),
            (cut(66780, 0.01, 0.75, 0.88), cut(66772, 0.05, 0.95, 1.1), 82)], 1):
        save(f"wood_break_{n:02}", mix((band(crack, high=8500), -3, 0), (band(splinters, high=6000), -6, 0.03), (thump(hz, 0.08), -5, 0)), -16)

    for n, (pitch, rubble, stones) in enumerate([
            (1.0, cut(567249, 0.50, 1.3), cut(336023, 1.17, 1.6)), (0.9, cut(567249, 1.56, 1.5), cut(336023, 1.95, 1.3)),
            (1.1, cut(567249, 2.13, 1.3), cut(336023, 0.81, 1.5)), (0.95, cut(336023, 1.52, 1.6), cut(567249, 0.01, 1.3)),
            (1.05, cut(567249, 1.82, 1.4), cut(336023, 2.19, 1.3))], 1):
        save(f"brick_break_{n:02}", mix((cut(522099, 0.0, 0.7, pitch), -3, 0), (band(rubble, high=7000), -7, 0.05), (band(stones, high=7000), -11, 0.12)), -16)

    # The whole loop as it is, to go round without a seam: only a level, the other song's.
    phonk = recording(785479)
    subprocess.run(["ffmpeg", "-loglevel", "error", "-y", "-f", "f32le", "-ar", str(SR), "-ac", "1", "-i", "-", "-af", "volume=-5.8dB",
                    "-c:a", "libvorbis", "-q:a", "6", os.path.join(out, "phonk.ogg")], input=phonk.astype(np.float32).tobytes(), check=True)


main()
