import unittest
import zlib
from capture_uart import capture, read_exact


class Port:
    def __init__(self, payload, mode='thumb', corrupt=False, header=None):
        self.data = bytearray()
        self.payload = payload
        self.mode = mode
        self.commands = []
        self.corrupt = corrupt
        self.header = header

    def reset_input_buffer(self):
        self.data.clear()

    def read(self, n):
        # Serial reads may be short and payload includes arbitrary CR/LF bytes.
        n = min(n, 17, len(self.data))
        out = bytes(self.data[:n])
        del self.data[:n]
        return out

    def write(self, command):
        self.commands.append(command)
        if b'help' in command:
            self.data += b'LOG OFF\r\nCAMERA READY: snap | dump thumb | dump nv12\r\n'
        elif command == b'snap\r':
            self.data += b'ISP frame done frame=0x00000004\r\n'
        elif command.startswith(b'dump '):
            kind = b'THUMB' if self.mode == 'thumb' else b'NV12'
            header = self.header or (b'THUMB 320 180 57600' if self.mode == 'thumb' else b'NV12 1920 1080 1920 1920 3110400')
            crc = zlib.crc32(self.payload) ^ int(self.corrupt)
            self.data += header + b'\r\n' + self.payload + b'\r\n' + kind + f' CRC32 0x{crc:08x}\r\n'.encode()


class CaptureTests(unittest.TestCase):
    def test_thumbnail_short_reads_and_binary_newlines(self):
        payload = bytes(range(256)) * 225
        port = Port(payload)
        data, crc, frame = capture(port, 'thumb', 2)
        self.assertEqual(data, payload)
        self.assertEqual(crc, zlib.crc32(payload))
        self.assertIn(b'00000004', frame)
        self.assertEqual(port.commands[-1], b'dump thumb\r')

    def test_full_nv12(self):
        payload = (bytes(range(256)) * ((3110400 + 255)//256))[:3110400]
        self.assertEqual(len(payload), 3110400)
        data, crc, _ = capture(Port(payload, 'nv12'), 'nv12', 5)
        self.assertEqual(data, payload)
        self.assertEqual(crc, zlib.crc32(payload))

    def test_crc_rejected(self):
        with self.assertRaisesRegex(RuntimeError, 'CRC32'):
            capture(Port(bytes(57600), corrupt=True), 'thumb', 2)

    def test_header_rejected(self):
        with self.assertRaisesRegex(RuntimeError, 'header'):
            capture(Port(bytes(57600), header=b'THUMB 1 1 1'), 'thumb', 2)

    def test_truncation(self):
        with self.assertRaisesRegex(RuntimeError, 'Incomplete'):
            read_exact(Port(b''), 5, 0.001)
