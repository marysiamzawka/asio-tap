"""Null test: compare the tap's capture WAV against asiohost's reference WAV.

Both are float32 WAVs written by our own WavWriter. The tap should contain exactly the
same frames as the reference, in the same order; this reports length, alignment and
any sample that differs.

usage: python -I compare_wav.py <reference.wav> <tap_capture.wav>
"""
import array
import struct
import sys


def read_float_wav(path):
    with open(path, "rb") as f:
        data = f.read()
    if data[:4] != b"RIFF" or data[8:12] != b"WAVE":
        raise ValueError(f"{path}: not a WAV")
    pos = 12
    channels = rate = None
    samples = None
    while pos + 8 <= len(data):
        cid, size = data[pos:pos + 4], struct.unpack_from("<I", data, pos + 4)[0]
        body = data[pos + 8:pos + 8 + size]
        if cid == b"fmt ":
            tag, channels, rate = struct.unpack_from("<HHI", body)
            if tag != 3:
                raise ValueError(f"{path}: not float WAV (tag {tag})")
        elif cid == b"data":
            samples = array.array("f")
            samples.frombytes(body[: len(body) - len(body) % 4])
        pos += 8 + size + (size & 1)
    return channels, rate, samples


def main():
    ref_path, tap_path = sys.argv[1], sys.argv[2]
    rc, rr, ref = read_float_wav(ref_path)
    tc, tr, tap = read_float_wav(tap_path)
    print(f"reference: {rc} ch, {rr} Hz, {len(ref) // rc} frames")
    print(f"tap:       {tc} ch, {tr} Hz, {len(tap) // tc} frames")
    if (rc, rr) != (tc, tr):
        print("RESULT FAIL format mismatch")
        return 1

    # find where the reference starts inside the tap (should be offset 0)
    probe = ref[: rc * 64]
    offset = None
    for start in range(0, min(len(tap) - len(probe), rc * 48000) + 1, rc):
        if tap[start:start + len(probe)] == probe:
            offset = start // rc
            break
    if offset is None:
        print("RESULT FAIL reference start not found in tap capture")
        return 1

    n = min(len(ref), len(tap) - offset * rc)
    diff = sum(1 for i in range(n) if ref[i] != tap[offset * rc + i])
    print(f"aligned at tap frame {offset}; compared {n // rc} frames; differing samples: {diff}")
    print("RESULT " + ("PASS bit-identical" if diff == 0 else f"FAIL {diff} samples differ"))
    return 0 if diff == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
