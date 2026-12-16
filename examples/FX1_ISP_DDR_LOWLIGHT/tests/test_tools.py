import contextlib
import io
from pathlib import Path
import struct
import sys
import unittest
from unittest.mock import patch
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parents[1]/'tools'))
import upload_raw as upload
from capture_ddr import decode_yuv
import numpy as np


class WirePort:
    def __init__(self, data):
        self.data = data
        self.received = bytearray()
        self.lines = []
        self.nak = True
        self.lost_ack = True

    def write(self, data):
        if data.startswith(b'upload '):
            self.lines.append(b'READY 1024\r\n')
            return
        pos, n, crc = struct.unpack('<III', data[:12])
        payload = data[12:]
        assert len(payload) == n and zlib.crc32(payload) == crc
        if self.nak:
            self.nak = False
            self.lines.append(f'NAK {pos}\r\n'.encode())
            return
        if pos == len(self.received):
            self.received.extend(payload)
        else:
            assert self.received[pos:pos+n] == payload  # idempotent retry
        if self.lost_ack:
            self.lost_ack = False
            return
        self.lines.append(f'ACK {pos+n}\r\n'.encode())
        if len(self.received) == len(self.data):
            self.lines.append(f'DONE 0 CRC32 0x{zlib.crc32(self.received):08x}\r\n'.encode())

    def flush(self):
        pass

    def readline(self):
        return self.lines.pop(0) if self.lines else b''


class ToolsTests(unittest.TestCase):
    def test_real_raw_conversion(self):
        raw = (upload.DEFAULT_SOURCE/upload.FILES[0]).read_bytes()
        result = upload.convert_raw(raw)
        source = np.frombuffer(raw, dtype='<u2')
        dest = np.frombuffer(result, dtype='<u2')
        self.assertTrue(np.array_equal(dest, source >> 6))
        self.assertLessEqual(int(dest.max()), 1023)
        self.assertEqual(len(result), 8171520)
        broken = bytearray(raw)
        broken[0] |= 1
        with self.assertRaises(ValueError):
            upload.convert_raw(broken)
        with self.assertRaises(ValueError):
            upload.convert_raw(raw[:-2])

    def test_decode_planar_and_nv12(self):
        y = bytes([100]*16)
        u, v = bytes([90, 95, 100, 105]), bytes([150, 155, 160, 165])
        planar = decode_yuv(y+u+v, 4, 4)
        interleaved = bytes(x for pair in zip(u, v) for x in pair)
        self.assertTrue(np.array_equal(planar, decode_yuv(y+interleaved, 4, 4, 'nv12')))
        np.testing.assert_array_equal(planar[0, 0], [131, 97, 33])
        neutral = decode_yuv(bytes([255]*16+[128]*8), 4, 4)
        self.assertTrue(np.all(neutral == 255))
        with self.assertRaises(ValueError):
            decode_yuv(b'', 4, 4)

    def test_upload_crc_nak_and_lost_ack(self):
        data = bytes(range(256))*9
        port = WirePort(data)
        original = upload.wait_line
        def fast_wait(p, prefixes, seconds=10):
            if not p.lines:
                raise TimeoutError('simulate lost ACK')
            return original(p, prefixes, seconds)
        with patch.object(upload, 'wait_line', fast_wait), contextlib.redirect_stdout(io.StringIO()):
            upload.upload(port, 0, data)
        self.assertEqual(bytes(port.received), data)


if __name__ == '__main__':
    unittest.main()
