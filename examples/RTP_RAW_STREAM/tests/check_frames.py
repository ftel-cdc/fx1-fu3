#!/usr/bin/env python3
"""Compare the PPM frames saved by rtp_raw_recv.py with the host test pattern.

  check_frames.py <dir> <frames>

Frame k (frame_00000k.ppm, k = 1..frames) must equal pattern f = k - 1 of
tests/host_rtp_raw.c: R = (x + 3f) & 255, G = (y + 5f) & 255, B = (x ^ y) & 255.
"""
import os
import sys


def read_ppm(path):
    with open(path, "rb") as fh:
        data = fh.read()
    fields, pos = [], 0
    while len(fields) < 4:
        while data[pos:pos + 1].isspace():
            pos += 1
        end = pos
        while not data[end:end + 1].isspace():
            end += 1
        fields.append(data[pos:end])
        pos = end
    pos += 1
    assert fields[0] == b"P6" and fields[3] == b"255", path
    return int(fields[1]), int(fields[2]), data[pos:]


def expected(w, h, f):
    out = bytearray(w * h * 3)
    i = 0
    for y in range(h):
        g = (y + 5 * f) & 255
        for x in range(w):
            out[i] = (x + 3 * f) & 255
            out[i + 1] = g
            out[i + 2] = (x ^ y) & 255
            i += 3
    return bytes(out)


def main():
    folder, n = sys.argv[1], int(sys.argv[2])
    bad = 0
    for k in range(1, n + 1):
        path = os.path.join(folder, "frame_%06d.ppm" % k)
        if not os.path.exists(path):
            print("MISSING", path)
            bad += 1
            continue
        w, h, pix = read_ppm(path)
        want = expected(w, h, k - 1)
        if pix != want:
            first = next(i for i in range(min(len(pix), len(want))) if pix[i] != want[i]) \
                if len(pix) == len(want) else -1
            print("DIFF %s first byte %d (pixel %d)" % (path, first, first // 3))
            bad += 1
        else:
            print("OK   %s %dx%d" % (path, w, h))
    print("RTP_RAW host test: %s (%d of %d frames bit-exact)" % ("PASS" if not bad else "FAIL", n - bad, n))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
