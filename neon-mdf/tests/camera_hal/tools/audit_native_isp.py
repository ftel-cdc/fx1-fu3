#!/usr/bin/env python3
"""Read-only receiver-local native handoff preflight; NOT execution acceptance.

No producer imports, copying, downloads or manifest required. Run after manual
handoff. Native package semantics still require the real decoder probe.
"""
import hashlib
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys

RUNTIME = Path(__file__).resolve().parents[3] / 'components/neon_camera_runtime'
HEADERS = ('isp_bin.h', 'isp_3a.h', 'isp_iq_setting.h',
           'isp_iq_interpolation.h', 'isp_types.h', 'isp_iq.h',
           'isp_trigger_interpolation.h')
REQUIRED = {
    '3a': ('isp_ae_startup_controls', 'isp_awb_startup_controls',
           'isp_ae_update_for_mode_stateful', 'isp_awb_update_for_lux_stateful_debug',
           'isp_ae_measure_current_luma'),
    'iq': ('isp_iq_frame_setting_with_triggers', 'isp_iq_lsc_setting',
           'isp_iq_lsc_coefficient', 'isp_iq_bpc_setting', 'isp_iq_gamma_setting',
           'isp_iq_cnf_setting', 'isp_iq_noise_setting', 'isp_iq_sharpness_setting',
           'isp_iq_gtm_setting', 'isp_iq_dg_setting', 'isp_iq_csc_setting',
           'isp_iq_demosaic_setting', 'isp_iq_input_setting', 'isp_iq_wb_setting',
           'isp_iq_bpc_coordinate'),
    'sdk': ('isp_bin_open', 'isp_package_decode', 'isp_pipeline_block_find'),
}


def ar_members(data):
    """Inspect real archive member bytes; reject thin archives/external paths."""
    if not data.startswith(b'!<arch>\n'):
        raise ValueError('requires ordinary ar archive (no thin/external members)')
    pos = 8
    while pos < len(data):
        header = data[pos:pos + 60]
        if len(header) != 60 or header[58:] != b'`\n':
            raise ValueError('invalid ar member header')
        size = int(header[48:58])
        if size < 0:
            raise ValueError('negative ar member size')
        name = header[:16].decode('ascii').strip()
        begin = pos + 60
        end = begin + size
        if end > len(data):
            raise ValueError('truncated ar member')
        if name not in ('/', '//', '/SYM64/'):
            payload = data[begin:end]
            if name.startswith('#1/'):
                payload = payload[int(name[3:]):]
            yield name, payload
        pos = end + (size & 1)
    if pos != len(data):
        raise ValueError('invalid ar padding')


def main():
    errors = []
    # Compact receiver snapshot: hashes only, never open producer paths.
    try:
        for record in json.loads((RUNTIME/'SOURCES.json').read_text()):
            path = RUNTIME/record['copy']
            if not path.resolve().is_relative_to(RUNTIME.resolve()):
                raise ValueError(f'copy escapes receiver: {path}')
            if path.is_symlink() or path.stat().st_nlink != 1 or hashlib.sha256(path.read_bytes()).hexdigest() != record['sha256']:
                raise ValueError(f'physical input/hash mismatch: {path}')
    except (OSError, ValueError, KeyError) as exc:
        errors.append(str(exc))
    readelf = shutil.which('readelf')
    nm = shutil.which('nm')
    if not readelf or not nm:
        errors.append('readelf and nm are required for member attributes/symbols')
    include = RUNTIME / 'algorithms/isp_3a/include'
    pending = [include / 'isp' / h for h in HEADERS]
    files = set()
    while pending:
        path = pending.pop()
        if path in files:
            continue
        files.add(path)
        if not path.is_file():
            errors.append(f'missing native public header: {path}')
            continue
        if path.is_symlink() or not path.resolve().is_relative_to(include.resolve()):
            errors.append(f'header must be a receiver-local regular file: {path}')
            continue
        for quoted, angled in re.findall(r'^\s*#\s*include\s*(?:"([^"]+)"|<([^>]+)>)', path.read_text(), re.M):
            header = quoted or angled
            if header in ('stdint.h', 'stddef.h', 'stdbool.h'):
                continue
            target = path.parent / header if quoted else include / header
            if target.is_symlink() or not target.resolve().is_relative_to(include.resolve()):
                errors.append(f'include must stay in receiver native include tree: {target}')
            else:
                pending.append(target.resolve())
    for kind in REQUIRED:
        files.add(RUNTIME / f'algorithms/isp_3a/lib/fx1/libisp_{kind}.a')
    for stem in ('sensormodule', 'tuned'):
        files.add(RUNTIME / f'tuning/imx274/fpt.{stem}.sony_imx274.bin')
    for path in sorted(files):
        if not path.is_file():
            if path.suffix != '.h':
                errors.append(f'missing handoff artifact: {path}')
            continue
        if path.is_symlink() or not path.resolve().is_relative_to(RUNTIME.resolve()):
            errors.append(f'artifact must be receiver-local: {path}')
            continue
        data = path.read_bytes()
        print(f'{hashlib.sha256(data).hexdigest()}  {path.relative_to(RUNTIME)}')
        if path.suffix != '.a':
            continue
        try:
            members = list(ar_members(data))
            if not members:
                raise ValueError('empty archive')
            for name, member in members:
                if len(member) < 52 or member[:6] != b'\x7fELF\x01\x01':
                    raise ValueError(f'{name}: expected ELF32 little-endian')
                elf_type, machine = struct.unpack_from('<HH', member, 16)
                flags = struct.unpack_from('<I', member, 36)[0]
                if elf_type != 1 or machine != 243 or flags != 1:
                    raise ValueError(f'{name}: requires RV32 REL/RVC/ilp32 soft-float, machine={machine} flags={flags:#x}')
            if readelf and nm:
                attributes = subprocess.check_output([readelf, '-A', str(path)], text=True)
                arch = re.findall(r'Tag_RISCV_arch:\s*"([^"]+)"', attributes)
                if len(arch) != len(members):
                    raise ValueError('every object must declare RISC-V ISA attributes')
                expected = {'m', 'c', 'zicsr', 'zifencei'}
                for value in arch:
                    parts = value.split('_')
                    extensions = {re.sub(r'\d+p\d+$', '', x) for x in parts[1:]}
                    if not re.fullmatch(r'rv32i\d+p\d+', parts[0]) or not expected <= extensions or extensions - expected - {'zmmul', 'zca'}:
                        raise ValueError(f'unsupported FX1 ISA: {value}')
                symbols = subprocess.check_output([nm, '-g', '--defined-only', str(path)], text=True)
                exported = set(re.findall(r'^\s*[0-9a-fA-F]+\s+[A-Za-z]\s+(\S+)$', symbols, re.M))
                if any(x.startswith(('fpt_3a_', 'fpt_iq_')) for x in exported):
                    raise ValueError('FPT distribution detected; not a native component archive')
                kind = path.stem.removeprefix('libisp_')
                absent = set(REQUIRED[kind]) - exported
                if absent:
                    raise ValueError('missing native symbols: ' + ', '.join(sorted(absent)))
        except (ValueError, subprocess.CalledProcessError) as exc:
            errors.append(f'{path}: {exc}')
    if errors:
        print('\n'.join(errors), file=sys.stderr)
        return 1
    print('PASS handoff structure/ISA/symbol preflight only; headers must match archive release; '
          'package decode, link extraction map and native execution still required')
    return 0


if __name__ == '__main__':
    sys.exit(main())
