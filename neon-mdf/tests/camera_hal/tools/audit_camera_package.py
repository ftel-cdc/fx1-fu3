#!/usr/bin/env python3
"""Offline distribution/build audit; binary semantics are tested by the RV32 probe."""
import hashlib
from pathlib import Path
import re

sdk = Path(__file__).resolve().parents[3]
component = sdk / "components"
runtime = component / "neon_camera_runtime"
artifacts = {
    "algorithms/isp_3a/include/fpt_3a.h": "50ab29439f6e0890725c01f846888bf4a6fc75e56de0e39009cfaa836c6050e3",
    "algorithms/isp_3a/include/fpt_iq.h": "b59aac73fd00391ea09bb59f372f7047713cb1c42dde2d715e00d180e2719d50",
    "algorithms/isp_3a/lib/fx1/libisp_3a.a": "682591bb353d39c9d981ad99584804e2af9e404351cbf2635882c16e25b83738",
    "tuning/imx675/fpt.sensormodule.sony_imx675.bin": "0bc2936ead25b7e53a6e86d0fee603b7206ce6892ef17d2c7c9d3c5d620ec43b",
    "tuning/imx675/fpt.tuned.sony_imx675.bin": "037571891dcabf6b73a7e5677ef67e51870ab2ca62e7dfb327075a3df6eb5690",
}
errors = []
for name, expected in artifacts.items():
    path = runtime / name
    if not path.is_file() or hashlib.sha256(path.read_bytes()).hexdigest() != expected:
        errors.append(f"missing/changed handoff artifact: {path}")

obsolete = (
    "neon_camera_legacy.h", "camera_legacy.c", "camera_legacy_config.c",
    "neon_camera_runtime_init.c", "camera_3a_reference.c", "ftel_isp_auto.c",
    "ftel_isp_auto_private.h", "ftel_isp_stats_adapter.c", "ftel_isp.h",
    "ftel_isp_freertos.c", "neon_isp.h", "neon_isp_events.h", "neon_isp_hw.h",
    "fx1_isp_simulation.c", "fx1_isp_simulation.h",
)
for root in [component, sdk / "rtos/services"]:
    for path in root.rglob("*"):
        if not path.is_file():
            continue
        if path.name in obsolete:
            errors.append(f"obsolete production orchestration: {path}")
        if path.suffix in {".c", ".h", ".cmake"} or path.name in {"CMakeLists.txt", "Kconfig"}:
            source = path.read_text()
            if re.search(r'#\s*include\s*[<"](?:[^">]*/)?(?:' + "|".join(map(re.escape, obsolete)) + r')[">]', source):
                errors.append(f"obsolete production include: {path}")
            if "isp_19_11" in source or re.search(r'#\s*include\s*[<"][^">]*(?:cJSON|json\.h)', source):
                errors.append(f"algorithm source/JSON dependency: {path}")
for path in runtime.rglob("*.json"):
    errors.append(f"runtime JSON asset: {path}")
archives = list((component / "driver/isp").rglob("libisp_3a.a")) + list(runtime.rglob("libisp_3a.a"))
if len(archives) != 1:
    errors.append(f"expected one handed-off archive, got {len(archives)}")
if errors:
    raise SystemExit("\n".join(errors))
print("PASS camera package audit: 5 exact handoff hashes; one archive; no legacy production owner, algorithm source import or JSON dependency")
