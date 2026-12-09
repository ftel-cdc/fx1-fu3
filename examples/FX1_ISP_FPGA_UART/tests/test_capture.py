import contextlib
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import zlib
sys.path.insert(0,str(Path(__file__).resolve().parents[1]/'tools'))
import capture_uart as capture

FRAME = b'ISP frame done size=1920x1080 NV12 frame=0x00000064 profile=0x00000002'
PAYLOAD = (bytes(range(256))*12150)  # exact 3,110,400 bytes, including CR/LF


def metadata_wire(count=8, frame=100, profile=2, indices=None):
    values = dict.fromkeys(capture.SNAPSHOT_FIELDS, 0)
    values.update(STATS_FRAME=frame, STATS_PROFILE=profile, AEC_LUX_Q16=0xffff8000,
                  AEC_TARGET=38, AEC_TARGET_Q16=38*65536, AEC_LUMA=50,
                  AEC_APPLIED_LINES=1000, AEC_APPLIED_GAIN_Q8=512,
                  AWB_MEASURED_CCT=5000, AWB_RED_Q8=384, AWB_BLUE_Q8=256,
                  WB_R_OVER_G_Q16=131072, WB_B_OVER_G_Q16=98304)
    body = b'META 2\r\n'+b''.join(f'{k}=0x{v:08x}\r\n'.encode() for k,v in values.items())
    body += f'RUN_COUNT=0x{count:08x}\r\n'.encode()
    for i in range(count):
        run = dict.fromkeys(capture.RUN_FIELDS, 0)
        run.update({k:v for k,v in values.items() if k in run})
        run.update(INDEX=(indices[i] if indices else i+1), STATS_FRAME=8*(i+1),
                   PROFILE_ID=i+3, SENSOR_APPLIED_LINES=1000, SENSOR_APPLIED_GAIN_Q8=512,
                   AEC_INPUT_LINES=900, AEC_INPUT_GAIN_Q8=256,
                   AEC_PROPOSED_LINES=1200, AEC_PROPOSED_GAIN_Q8=768)
        body += b'RUN'+b''.join(f' {k}=0x{v:08x}'.encode() for k,v in run.items())+b'\r\n'
    return body+f'META CRC32 0x{zlib.crc32(body):08x}\r\n'.encode()


class Port:
    def __init__(self, metadata=None, corrupt=False, header=None):
        self.data = io.BytesIO()
        self.metadata = metadata_wire() if metadata is None else metadata
        self.commands = []
        self.corrupt = corrupt
        self.header = header or b'NV12 1920 1080 1920 1920 3110400\r\n'

    def __enter__(self):
        return self

    def __exit__(self, *args):
        return False

    def reset_input_buffer(self):
        self.data = io.BytesIO()

    def read(self, n):
        return self.data.read(min(n,997))

    def write(self, command):
        self.commands.append(command)
        if b'help' in command:
            self.data = io.BytesIO(b'LOG OFF\r\nCAMERA READY: snap | dump nv12 | dump meta\r\n')
        elif command == b'snap\r':
            self.data = io.BytesIO(FRAME+b'\r\n')
        elif command == b'dump nv12\r':
            crc = zlib.crc32(PAYLOAD)^int(self.corrupt)
            self.data = io.BytesIO(self.header+PAYLOAD+f'\r\nNV12 CRC32 0x{crc:08x}\r\n'.encode())
        elif command in (b'dump rgb\r', b'dump thumb\r'):
            rgb = command == b'dump rgb\r'
            kind = b'RGB' if rgb else b'THUMB'
            payload = PAYLOAD[:1228800 if rgb else 57600]
            header = b'RGB 640 640 1920 1228800\r\n' if rgb else b'THUMB 320 180 57600\r\n'
            crc = zlib.crc32(payload)^int(self.corrupt)
            self.data = io.BytesIO(header+payload+b'\r\n'+kind+f' CRC32 0x{crc:08x}\r\n'.encode())
        elif command == b'dump meta\r':
            self.data = io.BytesIO(self.metadata)
        else:
            raise AssertionError(command)


class CaptureTests(unittest.TestCase):
    def test_full_nv12_metadata_and_order(self):
        port=Port()
        data,crc,frame,meta=capture.capture(port,timeout=1)
        self.assertEqual(len(data),3110400)
        self.assertEqual(data,PAYLOAD)
        self.assertEqual(crc,zlib.crc32(PAYLOAD))
        self.assertEqual(frame,FRAME)
        self.assertEqual(port.commands,[b'\rlog off\rhelp\r',b'snap\r',b'dump nv12\r',b'dump meta\r'])
        self.assertEqual(meta['RUN_COUNT'],8)
        self.assertEqual(len(meta['runs']),8)

    def test_rgb_metadata_and_crc(self):
        for count in (0, 15):
            port = Port(metadata_wire(count))
            data, crc, frame, meta = capture.capture(port, mode='rgb', timeout=1)
            self.assertEqual(data, PAYLOAD[:1228800])
            self.assertEqual(crc, zlib.crc32(data))
            self.assertEqual(frame, FRAME)
            self.assertEqual(meta['RUN_COUNT'], count)
            self.assertEqual(meta['timing_mode'], 0)
            self.assertEqual(port.commands[-2:], [b'dump rgb\r', b'dump meta\r'])
        with self.assertRaisesRegex(RuntimeError, 'CRC32'):
            capture.capture(Port(corrupt=True), mode='rgb', timeout=1)
        port = Port()
        self.assertEqual(len(capture.capture(port, mode='rgb', timeout=1, include_metadata=False)), 3)
        self.assertNotIn(b'dump meta\r', port.commands)

    def test_thumb_unchanged(self):
        data, crc, *_ = capture.capture(Port(), mode='thumb', timeout=1)
        self.assertEqual(data, PAYLOAD[:57600])
        self.assertEqual(crc, zlib.crc32(data))

    def test_rgb_cli_raw_png_overwrite(self):
        # A Pillow fixture makes PNG conversion testable with the stdlib host runner.
        calls = []
        def frombytes(mode, size, data):
            calls.append((mode, size, data))
            def save(output, format):
                self.assertEqual(format, 'PNG')
                output.write(b'PNG fixture')
            return SimpleNamespace(save=save)
        pillow = SimpleNamespace(Image=SimpleNamespace(frombytes=frombytes))
        with tempfile.TemporaryDirectory() as folder, contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            for suffix in ('rgb', 'png'):
                output = Path(folder)/('shot.'+suffix)
                output.write_bytes(b'old image')
                output.with_suffix('.json').write_text('old metadata')
                serial = SimpleNamespace(Serial=lambda *a, **kw: Port(metadata_wire(15)))
                args = ['capture_uart.py', 'mock', str(output), '--mode', 'rgb']
                with patch.object(sys, 'argv', args), patch.dict(sys.modules, {'serial': serial, 'PIL': pillow}):
                    with self.assertRaises(SystemExit):
                        capture.main()
                self.assertEqual(output.read_bytes(), b'old image')
                for flag in ('-f', '--overwrite'):
                    with patch.object(sys, 'argv', args+[flag]), patch.dict(sys.modules, {'serial': serial, 'PIL': pillow}):
                        self.assertEqual(capture.main(), 0)
                    self.assertEqual(output.read_bytes(), b'PNG fixture' if suffix == 'png' else PAYLOAD[:1228800])
                    metadata = json.loads(output.with_suffix('.json').read_text())
                    self.assertEqual((metadata['image_width'], metadata['image_height']), (640, 640))
                    self.assertEqual(metadata['RUN_COUNT'], 15)
                    self.assertEqual(metadata['image_mode'], 'rgb')
                    self.assertEqual(metadata['image_crc32'], f'{zlib.crc32(PAYLOAD[:1228800]):08x}')
            self.assertEqual(len(calls), 2)
            self.assertEqual(calls[0], ('RGB', (640, 640), PAYLOAD[:1228800]))

    def test_no_metadata(self):
        port=Port()
        self.assertEqual(len(capture.capture(port,timeout=1,include_metadata=False)),3)
        self.assertNotIn(b'dump meta\r',port.commands)

    def test_crc_and_header_rejected(self):
        with self.assertRaisesRegex(RuntimeError,'CRC32'):
            capture.capture(Port(corrupt=True),timeout=1)
        with self.assertRaisesRegex(RuntimeError,'header'):
            capture.capture(Port(header=b'NV12 1 1 1 1 1\r\n'),timeout=1)

    def test_truncation(self):
        with self.assertRaisesRegex(RuntimeError,'Incomplete'):
            capture.read_exact(Port(),5,.001)

    def test_cli_json_and_no_metadata(self):
        with tempfile.TemporaryDirectory() as folder, contextlib.redirect_stdout(io.StringIO()):
            for no_metadata in (False,True):
                output=Path(folder)/f'image_{no_metadata}.nv12'
                port=Port()
                serial=SimpleNamespace(Serial=lambda *a,**kw:port)
                args=['capture_uart.py','mock',str(output),'--mode','nv12']
                if no_metadata: args.append('--no-metadata')
                with patch.object(sys,'argv',args),patch.dict(sys.modules,{'serial':serial}):
                    self.assertEqual(capture.main(),0)
                self.assertEqual(output.read_bytes(),PAYLOAD)
                self.assertEqual(output.with_suffix('.json').exists(),not no_metadata)
                if not no_metadata:
                    saved=json.loads(output.with_suffix('.json').read_text())
                    self.assertEqual(saved['RUN_COUNT'],8)
                    self.assertEqual(saved['runs'][0]['r_gain'],1.5)
                    self.assertEqual(saved['image_crc32'],f'{zlib.crc32(PAYLOAD):08x}')

    def test_cli_refuses_existing(self):
        with tempfile.TemporaryDirectory() as folder,contextlib.redirect_stderr(io.StringIO()):
            output=Path(folder)/'shot.nv12'
            output.with_suffix('.json').write_text('keep')
            with patch.object(sys,'argv',['capture_uart.py','mock',str(output)]):
                with self.assertRaises(SystemExit): capture.main()
            self.assertFalse(output.exists())
            self.assertEqual(output.with_suffix('.json').read_text(),'keep')


class MetadataTests(unittest.TestCase):
    def test_counts_0_8_15_and_conversions(self):
        for count in (0,8,15):
            meta=capture.read_metadata(Port(metadata_wire(count)),FRAME,1)
            self.assertEqual(meta['RUN_COUNT'],count)
            self.assertEqual(len(meta['runs']),count)
            self.assertEqual(meta['lux'],-.5)
            self.assertEqual(meta['target'],38)
            self.assertEqual(meta['luma'],50)
            self.assertAlmostEqual(meta['exp_ms'],15.0)
            self.assertEqual(meta['gain_x'],2)
            self.assertEqual(meta['cct'],5000)
            self.assertEqual(meta['r_gain'],1.5)
            self.assertEqual(meta['raw_hex']['AEC_LUX_Q16'],'0xffff8000')
            if count:
                run=meta['runs'][-1]
                self.assertEqual(run['index'],count)
                self.assertEqual(run['stats_frame'],8*count)
                self.assertEqual(run['profile_id'],count+2)
                self.assertEqual(run['proposed_gain_x'],3)
                self.assertEqual(run['gain_x'],2)
                self.assertEqual(run['lux'],-.5)

    def test_crc_includes_history_and_count(self):
        for wire in (
            metadata_wire().replace(b'RUN_COUNT=0x00000008',b'RUN_COUNT=0x00000007'),
            metadata_wire().replace(b'SENSOR_APPLIED_LINES=0x000003e8',b'SENSOR_APPLIED_LINES=0x000003e9',1),
        ):
            with self.assertRaisesRegex(RuntimeError,'CRC32'):
                capture.read_metadata(Port(wire),FRAME,1)

    def test_wrong_count_and_index(self):
        with self.assertRaisesRegex(RuntimeError,'RUN_COUNT'):
            capture.read_metadata(Port(metadata_wire(16)),FRAME,1)
        for indices in ([2],[1,1],[1,3]):
            with self.assertRaisesRegex(RuntimeError,'index/order'):
                capture.read_metadata(Port(metadata_wire(len(indices),indices=indices)),FRAME,1)

    def test_truncated_and_malformed_records(self):
        wire=metadata_wire(1).replace(b'PROFILE_ID=',b'UNKNOWN=')
        with self.assertRaisesRegex(RuntimeError,'Malformed'):
            capture.read_metadata(Port(wire),FRAME,1)
        with self.assertRaisesRegex(RuntimeError,'Timeout'):
            capture.read_metadata(Port(metadata_wire()[:-12]),FRAME,.01)

    def test_identity_mismatch(self):
        for wire in (metadata_wire(frame=101),metadata_wire(profile=3)):
            with self.assertRaisesRegex(RuntimeError,'match'):
                capture.read_metadata(Port(wire),FRAME,1)

    def test_real_c_snapshot_with_frozen_eight_run_prefix(self):
        binary=Path(__file__).resolve().parents[1]/'build/native-200k/capture_meta_tests'
        wire=subprocess.check_output([str(binary),'--wire'])
        meta=capture.read_metadata(Port(wire),b'frame=0xffffffff profile=0x00000002',1)
        self.assertEqual(meta['RUN_COUNT'],8)
        self.assertEqual(meta['runs'][-1]['index'],8)
        self.assertEqual(meta['runs'][0]['lux'],-.5)
        self.assertEqual(meta['wb_r_over_g'],2)


if __name__=='__main__':
    unittest.main()
