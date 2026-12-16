"""Checks a loopback recording of asiohost's test tone (L 440 Hz, R 660 Hz) for glitches.

For a pure sine x, x[n+1] + x[n-1] - 2cos(w) x[n] == 0. Clicks, dropouts, skips or
repeated blocks break that, so the residual (relative to the tone amplitude) is a
sensitive glitch detector. Also reports level, measured frequency and silent gaps.

usage: python -I analyze_tone.py <capture.wav> [--f0 440 --f1 660]
"""
import array
import math
import struct
import sys


def read_float_wav(path):
    with open(path, "rb") as f:
        data = f.read()
    pos, channels, rate, samples = 12, None, None, None
    while pos + 8 <= len(data):
        cid, size = data[pos:pos + 4], struct.unpack_from("<I", data, pos + 4)[0]
        body = data[pos + 8:pos + 8 + size]
        if cid == b"fmt ":
            tag, channels, rate = struct.unpack_from("<HHI", body)
            if tag != 3:
                raise ValueError("expected a float WAV")
        elif cid == b"data":
            samples = array.array("f")
            samples.frombytes(body[: len(body) - len(body) % 4])
        pos += 8 + size + (size & 1)
    return channels, rate, samples


def analyze(x, rate, f, label):
    # active region: from first to last sample above -60 dBFS, trimmed by 50 ms
    thr = 1e-3
    first = next((i for i, v in enumerate(x) if abs(v) > thr), None)
    last = next((i for i in range(len(x) - 1, -1, -1) if abs(x[i]) > thr), None)
    if first is None:
        print(f"{label}: SILENT")
        return False
    a, b = first + rate // 20, last - rate // 20
    seg = x[a:b]
    n = len(seg)
    rms = math.sqrt(sum(v * v for v in seg) / n)
    amp = rms * math.sqrt(2)

    # frequency from rising zero crossings (linear interpolation)
    cross = []
    for i in range(1, n):
        if seg[i - 1] < 0 <= seg[i]:
            cross.append(i - 1 + (-seg[i - 1]) / (seg[i] - seg[i - 1]))
    f_est = (len(cross) - 1) * rate / (cross[-1] - cross[0]) if len(cross) > 2 else 0.0

    # residual glitch detector, using the measured frequency
    c = 2 * math.cos(2 * math.pi * f_est / rate)
    res = [abs(seg[i + 1] + seg[i - 1] - c * seg[i]) / amp for i in range(1, n - 1)]
    worst = max(res)
    glitches = []
    for i, r in enumerate(res):
        if r > 0.02 and (not glitches or i - glitches[-1] > rate // 100):
            glitches.append(i)

    # silent gaps inside the active region (> 2 ms of near-zero)
    gaps, run = 0, 0
    for v in seg:
        if abs(v) < amp * 0.01:
            run += 1
        else:
            if run > rate // 500 + 10:
                gaps += 1
            run = 0

    ok = worst < 0.02 and gaps == 0
    print(f"{label}: active {n / rate:.2f} s, level {20 * math.log10(rms):.1f} dBFS, "
          f"freq {f_est:.3f} Hz ({(f_est / f - 1) * 1e6:+.0f} ppm vs {f}), "
          f"residual max {worst:.5f} of amplitude, glitch events {len(glitches)}, silent gaps {gaps}"
          f" -> {'CLEAN' if ok else 'GLITCHES'}")
    for g in glitches[:10]:
        print(f"    glitch at {(a + g + 1) / rate:.3f} s (residual {res[g]:.4f})")
    return ok


def main():
    path = sys.argv[1]
    f0 = float(sys.argv[sys.argv.index("--f0") + 1]) if "--f0" in sys.argv else 440.0
    f1 = float(sys.argv[sys.argv.index("--f1") + 1]) if "--f1" in sys.argv else 660.0
    ch, rate, s = read_float_wav(path)
    left, right = s[0::ch], s[1::ch]
    ok = analyze(left, rate, f0, "L") & analyze(right, rate, f1, "R")
    print("RESULT " + ("CLEAN" if ok else "GLITCHES"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
