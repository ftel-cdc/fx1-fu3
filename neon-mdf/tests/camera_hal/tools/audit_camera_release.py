#!/usr/bin/env python3
"""Read-only, offline release inventory. Does not compile/import algorithm code.
Object identity and candidate header mtimes are observations, not a publisher
ABI manifest. Run the separate guarded candidate probe to exercise actual calls.
"""
import hashlib
from pathlib import Path
import shutil
import subprocess

workspace = Path(__file__).resolve().parents[5]
source = workspace / 'isp_19_11'
runtime = workspace / 'fx1-fu3/neon-mdf/components/neon_camera_runtime'
archive = runtime / 'algorithms/isp_3a/lib/fx1/libisp_3a.a'
build = source / 'build/fx1-release'

def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()

def command(name):
    found = shutil.which('riscv-none-elf-' + name)
    if not found:
        candidate = Path('/opt/toolchains/riscv-none-elf/bin') / ('riscv-none-elf-' + name)
        if candidate.is_file():
            found = str(candidate)
    if not found:
        raise SystemExit('Missing cross tool: ' + name)
    return found

def run(name, *args):
    return subprocess.check_output([command(name), *map(str,args)])

for path in sorted((runtime / 'algorithms/isp_3a').rglob('*')):
    if path.is_file():
        print(path.relative_to(workspace), path.stat().st_size, digest(path))
for path in sorted((runtime / 'tuning').rglob('*.bin')):
    print(path.relative_to(workspace), path.stat().st_size, digest(path))
distribution = build / 'distribution/libisp_3a.a'
print('Source distribution byte-identical:', distribution.is_file() and digest(distribution)==digest(archive))
for member in run('ar','t',archive).decode().splitlines():
    content = run('ar','p',archive,member)
    candidates = list((build / 'CMakeFiles/isp_3a_distribution.dir').rglob(member))
    matches = [p for p in candidates if digest(p)==hashlib.sha256(content).hexdigest()]
    print('Archive member/build-object identity:', member, bool(matches))
print('Candidate public header closure (NOT imported into production SDK):')
for name in ['isp_types.h','isp_bin.h','isp_iq.h','isp_iq_setting.h','isp_iq_interpolation.h','isp_trigger_interpolation.h','isp_af.h']:
    path = source / 'include/isp' / name
    print(path.relative_to(workspace),path.stat().st_size,digest(path))
print('Public install declaration:', 'install(DIRECTORY include/' in (source / 'CMakeLists.txt').read_text())
print('Distribution receiver documentation promises fpt_3a.h; no versioned IQ/AF header-hash manifest found in distribution.')
print('Exported symbols:')
print(run('nm','-g','--defined-only',archive).decode())
print('Architecture attributes:')
print(run('readelf','-A',archive).decode())
