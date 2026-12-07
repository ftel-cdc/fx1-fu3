import unittest
import zlib
from capture_uart import capture, read_exact, read_metadata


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


def metadata_wire(zones=None, available=True, frame=4, context=7, enabled=True):
    if zones is None:
        # 16x16 grid, each row is 66 or 68 pixels high. Every cell passes.
        zones = []
        for row in range(16):
            height = 2*((row+1)*540//16) - 2*(row*540//16)
            for col in range(16):
                count = 60*(height//2)
                zones.append((count*200, count*100, count*150, count))
    fields = [1, frame, 2, context, 1920, 1080, 4, int(available),
              16 if available else 0, 16 if available else 0, 5, 0, int(enabled)]
    wire = b'AWBMETA' + b''.join(f' {v:08x}'.encode() for v in fields) + b'\r\n'
    if available:
        global_values = tuple(sum(z[i] for z in zones) for i in range(4))
        for index, (r, g, b, count) in [(0xffffffff, global_values)] + list(enumerate(zones)):
            fields = [index, r >> 32, r & 0xffffffff, g >> 32, g & 0xffffffff, b >> 32, b & 0xffffffff, count]
            wire += b'AWBZONE' + b''.join(f' {v:08x}'.encode() for v in fields) + b'\r\n'
    return wire + f'AWBMETA CRC32 0x{zlib.crc32(wire):08x}\r\n'.encode()


class MetadataPort(Port):
    def __init__(self, wire):
        super().__init__(bytes(57600))
        self.wire = wire

    def write(self, command):
        if command == b'dump meta\r':
            self.commands.append(command)
            self.data += self.wire
        elif command == b'snap\r':
            self.commands.append(command)
            self.data += b'ISP frame done frame=0x00000004 profile=0x00000002\r\n'
        else:
            super().write(command)


class MetadataTests(unittest.TestCase):
    frame = b'ISP frame done frame=0x00000004 profile=0x00000002'

    def test_full_capture_and_roi_geometry(self):
        port = MetadataPort(metadata_wire())
        data, crc, frame, meta = capture(port, 'thumb', 2, include_metadata=True)
        self.assertEqual(len(data), 57600)
        self.assertEqual(len(meta['grid']), 256)
        self.assertEqual(len(meta['native_rois']), 16)
        self.assertEqual({r['height'] for r in meta['grid']}, {66, 68})
        self.assertEqual(meta['global_roi']['valid_cells'], 518400)
        for roi in meta['grid'] + meta['native_rois'] + [meta['global_roi']]:
            self.assertTrue(roi['valid'])
            self.assertEqual(roi['valid_fraction'], 1)
            self.assertEqual(roi['rg'], 2)
            self.assertEqual(roi['bg'], 1.5)
        self.assertEqual(meta['native_rois'][0]['total_cells'], 32400)
        self.assertEqual(port.commands[-2:], [b'dump meta\r', b'dump thumb\r'])
        self.assertFalse(meta['per_frame_integrity_verified'])

    def test_missing_and_disabled(self):
        for enabled in (True, False):
            meta = read_metadata(MetadataPort(metadata_wire(available=False, enabled=enabled)), self.frame, 2)
            self.assertFalse(meta['available'])
            self.assertIsNone(meta['global_roi'])
            self.assertEqual(meta['reason'], 'matching_awb_stats_unavailable' if enabled else 'awb_stats_disabled')

    def test_zero_green_and_empty(self):
        zones = [(0, 0, 0, 0)]*256
        zones[0] = (20, 0, 10, 1)
        meta = read_metadata(MetadataPort(metadata_wire(zones)), self.frame, 2)
        self.assertFalse(meta['grid'][0]['valid'])
        self.assertIsNone(meta['grid'][0]['rg'])
        self.assertIsNone(meta['grid'][1]['bg'])

    def test_metadata_crc_rejected(self):
        wire = metadata_wire().replace(b'AWBMETA CRC32 0x', b'AWBMETA CRC32 0xf', 1)
        with self.assertRaisesRegex(RuntimeError, 'CRC32'):
            read_metadata(MetadataPort(wire), self.frame, 2)

    def test_wrong_frame_and_profile_rejected(self):
        with self.assertRaisesRegex(RuntimeError, 'match'):
            read_metadata(MetadataPort(metadata_wire(frame=5)), self.frame, 2)
        with self.assertRaisesRegex(RuntimeError, 'match'):
            read_metadata(MetadataPort(metadata_wire()), self.frame.replace(b'00000002', b'00000003'), 2)

    def test_population_bounds_rejected(self):
        zones = [(0, 0, 0, 0)]*256
        zones[0] = (0, 0, 0, 99999)
        with self.assertRaisesRegex(RuntimeError, 'bounds'):
            read_metadata(MetadataPort(metadata_wire(zones)), self.frame, 2)

    def test_invalid_sum_high_bits(self):
        zones = [(0, 0, 0, 0)]*256
        # The hardware sum is only 35 bits; reject an out-of-range high word.
        wire = metadata_wire(zones).replace(b'AWBZONE ffffffff 00000000', b'AWBZONE ffffffff 00000008', 1)
        with self.assertRaisesRegex(RuntimeError, 'index/sum'):
            read_metadata(MetadataPort(wire), self.frame, 2)
