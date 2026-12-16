#!/usr/bin/env python3
"""Build IMX675 SDK tuning/libs -> overwrite out -> handoff to fx1-fu3 -> build FX1_ISP_DDR_LOWLIGHT.

Modes:
  full (default): Rebuild SDK using tuning/imx675_demo & projects/imx675_demo/build.json
                  into isp-rtos-sdk_2_12/out/imx675-fx1-softfloat (clean overwrite),
                  copy libs + tuning bins into fx1-fu3/neon-mdf/components/neon_camera_runtime,
                  then build fx1_isp_ddr_lowlight.bin.
  native        : Build fx1_isp_ddr_lowlight.bin only using existing files in fx1-fu3.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile

APP_DIR = Path(__file__).resolve().parent.parent
BUILD_DIR = APP_DIR / 'build' / 'native-200k'
BIN_PATH = BUILD_DIR / 'fx1_isp_ddr_lowlight.bin'
REPO = APP_DIR.parents[1]
ROOT = APP_DIR.parents[2]
SDK = ROOT / 'isp-rtos-sdk_2_12'
SDK_BUILD = SDK / 'out' / 'imx675-fx1-softfloat'
SDK_PROJECT = SDK / 'projects' / 'imx675_demo' / 'build.json'
SDK_TUNING = SDK / 'tuning' / 'imx675_demo'
RUNTIME = REPO / 'neon-mdf' / 'components' / 'neon_camera_runtime'
VENDOR = RUNTIME / 'algorithms' / 'isp_3a'
TUNING_DST = RUNTIME / 'tuning' / 'imx274'
RISCV_PREFIX = '/opt/riscv-tools/xpack-riscv-none-elf-gcc-14.2.0-3/bin/riscv-none-elf-'

SOURCES = (
    'algorithms/3a/aec.c', 'algorithms/3a/awb.c', 'algorithms/3a/stats.c',
    'algorithms/iq.c', 'algorithms/iq_interpolation.c', 'core/isp_bin.c',
)
HEADERS = (
    'isp_3a.h', 'isp_bin.h', 'isp_types.h', 'isp_iq.h',
    'isp_iq_setting.h', 'isp_iq_interpolation.h', 'isp_trigger_interpolation.h',
)
LIBRARIES = tuple('libisp_' + name + '.a' for name in ('sdk', '3a', 'iq'))
# Copy IMX675 compiled tuning packages into the receiver tuning slot used by FX1_ISP_DDR_LOWLIGHT.
PACKAGE_MAP = (
    ('fpt.tuned.sony_imx675.bin', 'fpt.tuned.sony_imx274.bin'),
    ('fpt.sensormodule.sony_imx675.bin', 'fpt.sensormodule.sony_imx274.bin'),
    ('imx675_demo.manifest.json', 'imx274_demo.manifest.json'),
)


def digest(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def require(condition: bool, message: str):
    if not condition:
        raise RuntimeError(message)


def write_if_changed(path: Path, data: str):
    if not path.exists() or path.read_text() != data:
        path.write_text(data)


def run(cmd, cwd=ROOT):
    args = [str(x) for x in cmd]
    print('\n+ ' + shlex.join(args), flush=True)
    env = os.environ.copy()
    env.pop('LD_LIBRARY_PATH', None)
    env.pop('PYTHONHOME', None)
    env.pop('PYTHONPATH', None)
    env['PYTHONDONTWRITEBYTECODE'] = '1'
    subprocess.run(args, cwd=cwd, env=env, check=True)


def build_sdk_imx675(jobs: int):
    require(Path(RISCV_PREFIX + 'gcc').is_file(), 'Missing RV32 toolchain: ' + RISCV_PREFIX)
    require(SDK_PROJECT.is_file(), f'Missing SDK project: {SDK_PROJECT}')
    require(SDK_TUNING.is_dir(), f'Missing IMX675 tuning dir: {SDK_TUNING}')
    SDK_BUILD.mkdir(parents=True, exist_ok=True)
    toolchain = SDK_BUILD / 'fx1-softfloat.cmake'
    write_if_changed(toolchain, f'''set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_SYSTEM_PROCESSOR riscv32)
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
set(CMAKE_C_COMPILER "{RISCV_PREFIX}gcc")
set(CMAKE_AR "{RISCV_PREFIX}ar")
set(CMAKE_RANLIB "{RISCV_PREFIX}ranlib")
set(CMAKE_C_FLAGS_INIT "-march=rv32imc_zicsr_zifencei -mabi=ilp32 -ffunction-sections -fdata-sections")
''')
    run([
        'cmake', '-S', SDK, '-B', SDK_BUILD,
        '-DCMAKE_TOOLCHAIN_FILE=' + str(toolchain),
        '-DCMAKE_BUILD_TYPE=MinSizeRel',
        '-DCMAKE_C_FLAGS=-march=rv32imc_zicsr_zifencei -mabi=ilp32 -ffunction-sections -fdata-sections -Wall -Wextra -Werror',
        '-DISP_BUILD_TUNING=ON', '-DISP_BUILD_TESTS=OFF',
        '-DISP_BUILD_EXAMPLES=OFF', '-DISP_BUILD_SENSOR_PLUGIN=OFF',
        '-DISP_EMBED_TUNING=OFF', '-DPython3_EXECUTABLE=/usr/bin/python3',
        '-DISP_CAMERA_PROJECT=' + str(SDK_PROJECT),
        '-DISP_CAMERA_NAME=',
    ], cwd=ROOT)
    # Force clean regeneration of libs and IMX675 tuning bins in out/
    run([
        'cmake', '--build', SDK_BUILD, '--clean-first', '--target',
        'isp_sdk', 'isp_3a', 'isp_iq', 'isp_bins', '--parallel', str(max(1, jobs)),
    ], cwd=ROOT)
    manifest_path = SDK_BUILD / 'bins' / 'imx675_demo.manifest.json'
    require(manifest_path.is_file(), f'Missing manifest: {manifest_path}')
    manifest = json.loads(manifest_path.read_text())
    for artifact in manifest['artifacts'].values():
        path = SDK_BUILD / 'bins' / artifact['file']
        require(
            path.stat().st_size == artifact['bytes'] and digest(path) == artifact['sha256'],
            f'Package artifact mismatch: {path}',
        )
    files = sorted((SDK_TUNING / 'pipeline').glob('*.json')) + sorted((SDK_TUNING / '3a').glob('*.json'))
    require(len(files) == 17, f'Expected 17 IMX675 tuning JSON inputs, found {len(files)}')
    for path in files:
        key = 'tuning/' + path.relative_to(SDK_TUNING).as_posix()
        require(manifest['inputs'][key] == digest(path), f'Stale tuning JSON: {path}')
    require(
        json.loads((SDK_TUNING / '3a' / 'af.json').read_text())['enabled'] is False,
        'FX1_ISP_DDR_LOWLIGHT requires AF disabled in tuning/imx675_demo/3a/af.json',
    )


def handoff_imx675():
    pairs = [(SDK / rel, VENDOR / rel) for rel in SOURCES]
    pairs += [(SDK / 'include' / 'isp' / name, VENDOR / 'include' / 'isp' / name) for name in HEADERS]
    pairs += [(SDK_BUILD / name, VENDOR / 'lib' / 'fx1' / name) for name in LIBRARIES]
    pairs += [(SDK_BUILD / 'bins' / src, TUNING_DST / dst) for src, dst in PACKAGE_MAP]
    with tempfile.TemporaryDirectory(prefix='handoff-', dir=SDK_BUILD) as folder:
        staged = []
        for index, (source, target) in enumerate(pairs):
            require(source.is_file() and not source.is_symlink(), f'Invalid SDK input: {source}')
            require(target.parent.resolve().is_relative_to(RUNTIME.resolve()), f'Target escapes receiver: {target}')
            temp = Path(folder) / str(index)
            shutil.copyfile(source, temp)
            require(digest(temp) == digest(source), f'Copy mismatch: {source}')
            staged.append((temp, source, target))
        records = []
        for temp, source, target in staged:
            target.parent.mkdir(parents=True, exist_ok=True)
            os.replace(temp, target)
            require(
                not target.is_symlink() and target.stat().st_nlink == 1
                and not os.path.samefile(source, target) and digest(source) == digest(target),
                f'Physical copy verification failed: {target}',
            )
            records.append({
                'source': str(source.relative_to(SDK)),
                'copy': target.relative_to(RUNTIME).as_posix(),
                'sha256': digest(target),
            })
        manifest = RUNTIME / 'SOURCES.json'
        temp = Path(folder) / 'SOURCES.json'
        temp.write_text(json.dumps(records, indent=2) + '\n')
        os.replace(temp, manifest)
    print(f'Copied and SHA256-verified {len(pairs)} physical IMX675 SDK files into fx1-fu3.', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        'mode',
        nargs='?',
        choices=('full', 'native'),
        default='full',
        help='full: rebuild tuning/imx675_demo + handoff + build .bin (default); native: build .bin only',
    )
    parser.add_argument('--clean', action='store_true', help='remove build/native-200k before building firmware')
    parser.add_argument('--test', action='store_true', help='run host C/Python unit tests after building')
    parser.add_argument('-j', '--jobs', type=int, default=4, help='parallel build jobs (default: 4)')
    args = parser.parse_args()

    try:
        if args.mode == 'full':
            build_sdk_imx675(args.jobs)
            handoff_imx675()

        if args.clean and BUILD_DIR.exists():
            print(f'+ rm -rf {BUILD_DIR}', flush=True)
            shutil.rmtree(BUILD_DIR)

        target = 'test' if args.test else 'all'
        run([
            'make', f'-j{max(1, args.jobs)}', '-C', APP_DIR, target,
            f'RISCV_PREFIX={RISCV_PREFIX}', 'HOST_PYTHON=/usr/bin/python3',
        ], cwd=APP_DIR)

        require(BIN_PATH.is_file(), f'Expected output missing: {BIN_PATH}')
        size = BIN_PATH.stat().st_size
        print(f'\nBUILD OK (IMX675 tuning): {BIN_PATH}')
        print(f'  size  : {size:,} bytes (limit 204,800)')
        print(f'  sha256: {digest(BIN_PATH)}')
        return 0
    except (OSError, RuntimeError, ValueError, KeyError, subprocess.CalledProcessError) as exc:
        print(f'ERROR: {exc}', file=sys.stderr, flush=True)
        return 1


if __name__ == '__main__':
    sys.exit(main())
