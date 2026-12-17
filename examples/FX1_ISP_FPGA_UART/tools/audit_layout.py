"""Check physical inputs and compiler dependencies against component boundaries."""
from pathlib import Path
import json
import sys
app = Path(__file__).resolve().parents[1]
repo = app.parents[1]
build = Path(sys.argv[1]).resolve()
toolchain_root = Path(sys.argv[2] + 'gcc').resolve().parents[1] if len(sys.argv) > 2 else None
allowed = [app, repo/'neon-mdf/components/driver',
           repo/'neon-mdf/components/neon_camera_runtime',
           repo/'neon-mdf/arch']
for path in app.rglob('*'):
    if not path.is_relative_to(app/'build'):
        assert not path.is_symlink(), f'nonphysical input: {path}'
assert (app/'config/profile.csrw').stat().st_nlink == 1
assert sorted(p.name for p in (app/'build').iterdir()) == ['native-200k']
assert sorted(p.name for p in app.glob('Makefile*')) == ['Makefile']
for dep in build.glob('*.d'):
    words = dep.read_text().replace('\\\n', ' ').split()
    for word in words[1:]:
        if word.endswith(':') or word == '\\':
            continue
        p = Path(word)
        p = (app/p).resolve() if not p.is_absolute() else p.resolve()
        # Freestanding compiler-provided stdint/stddef/etc are system headers.
        if p.suffix == '.h' and (p.is_relative_to('/opt/riscv-tools') or
                                 (toolchain_root and p.is_relative_to(toolchain_root))):
            continue
        assert any(p.is_relative_to(root) for root in allowed), (dep, p)
print('PASS native layout: one build, one Makefile, physical profile, component-only dependencies')

runtime = repo/'neon-mdf/components/neon_camera_runtime'
vendor = runtime/'algorithms/isp_3a'
records = json.loads((runtime/'SOURCES.json').read_text())
expected = {runtime/r['copy'] for r in records if r['copy'].startswith('algorithms/isp_3a/')}
actual = {p for p in vendor.rglob('*') if p.is_file()}
assert actual == expected, ('unexpected/missing receiver inputs', actual ^ expected)
for p in runtime.rglob('*'):
    assert p.suffix not in ('.o', '.obj', '.d', '.pyc'), ('intermediate build file', p)
    assert p.name not in ('build', 'build_info', '__pycache__'), ('intermediate directory', p)
for p in (vendor/'include').rglob('*'):
    if p.is_file():
        assert p.parent == vendor/'include/isp' and p.name.startswith('isp_') and p.suffix == '.h', p
assert not (vendor/'Makefile').exists()
print('PASS receiver cleanliness: manifest-only ISP handoff, no objects/build_info/HAL/sensor headers')
