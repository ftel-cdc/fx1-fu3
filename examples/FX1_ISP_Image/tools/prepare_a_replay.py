"""Offline A replay fixture. Never changes the producer or SDK handoff package.

The sidecar was captured with the old application BLC/LSC settings. Keep those
upstream settings fixed in this diagnostic package; the remaining IQ blocks
still use the handed-off library and authored tuning. Not board sensor tuning.
"""
import argparse
from array import array
import json
from pathlib import Path
import shutil
import subprocess
import sys
from validate_a_populations import validate

p = argparse.ArgumentParser(description=__doc__)
p.add_argument("--workspace", type=Path, required=True)
p.add_argument("--output", type=Path, required=True)
a = p.parse_args()
root, out = a.workspace.resolve(), a.output.resolve()
out.mkdir(parents=True, exist_ok=True)
producer = root / "isp_19_11"
copy = out / "producer-inputs"
for name in ("sensors", "modules", "boards", "tuning", "projects"):
    shutil.copytree(producer / name, copy / name, dirs_exist_ok=True)

def update(path, fn):
    data = json.loads(path.read_text())
    fn(data)
    path.write_text(json.dumps(data, indent=2) + "\n")

def mode(d):
    d["modes"][0]["mode"].update(width=2686, height=1518, raw_bits=12, line_length_pck=2800,
                                pixel_clock_hz=378000000,
                                bayer_pattern="RGGB")  # Package describes normalized post-CROP raster.
update(copy / "sensors/imx675/imx675_sensor.json", mode)
update(copy / "boards/imx675_reference_board/camera.json", lambda d:
       d["csi"]["mode_routes"][0].update(raw_bits=12))
pipeline = copy / "tuning/imx675_host_reference/pipeline"
update(pipeline / "input_formatter.json", lambda d: d.update(
    width=2686, height=1518, bpp=12, bayer_pattern="RGGB"))
update(copy / "projects/imx675_host_reference/build.json", lambda d: d["output_stream"].update(
    width=2686, height=1518, stride_y_bytes=2686, stride_uv_bytes=2686))
update(copy / "tuning/imx675_host_reference/3a/awb.json", lambda d:
       d["roi_screening"]["sample_thresholds_raw12"].update(underexposed=272, overexposed=3744))

legacy = root / "fx1-fu3/examples/FX1_ISP_Image/profile/profile.csrw"
mesh = [int(line.split()[1], 0) for line in legacy.read_text().splitlines()
        if line.startswith("LSC_COEF_DATA ")]
assert len(mesh) == 17 * 9 * 4
def blc(d):
    for gain in d["gain_regions"]:
        for cct in gain["cct_regions"]:
            cct.update(shared_pedestal=256, scale_R=0x11112, scale_Gr=0x11112,
                       scale_Gb=0x11112, scale_B=0x11112)
update(pipeline / "blc.json", blc)
def lsc(d):
    d["mesh_size"] = dict(width=17, height=9)
    for lux in d["lux_regions"]:
        for cct in lux["cct_regions"]:
            cct["mesh"] = {ch: [[mesh[(y*17+x)*4+c] / 262144 for x in range(17)]
                               for y in range(9)] for c, ch in enumerate(("R", "Gr", "Gb", "B"))}
update(pipeline / "lsc.json", lsc)
update(pipeline / "bpc.json", lambda d: d.update(enabled=True))
build = copy / "projects/imx675_host_reference/build.json"
for kind, filename in (("sensormodule", "sensor.bin"), ("project", "tuning.bin")):
    subprocess.run([sys.executable, str(producer / "tools/tuningc.py"), kind,
                    str(build), str(out / filename)], check=True)

raw = array("H")
raw.frombytes((root / "CC/A_raw_2688x1520_5376.raw").read_bytes())
assert sys.byteorder == "little" and len(raw) == 2688 * 1520
assert all((v & 63) == 0 for v in raw)
normalized = array("H", (v >> 4 for v in raw))
(out / "input.isp16").write_bytes(normalized.tobytes())
sidecar = json.loads((root / "CC/awb_ue_oe.json").read_text())
assert (sidecar["grid_columns"], sidecar["grid_rows"], sidecar["ue_threshold_raw12"],
        sidecar["oe_threshold_raw12"]) == (16, 16, 272, 3744)
zones = sidecar["images"]["A_raw_2688x1520_5376.raw"]
assert len(zones) == 256
for k, z in enumerate(zones):
    x, y = k % 16, k // 16
    pixels = 4 * (((x+1)*1343//16) - x*1343//16) * (((y+1)*759//16) - y*759//16)
    assert z["sample_count"] == pixels
    assert 0 <= z["ue_count"] + z["oe_count"] <= pixels
validate(normalized, mesh, zones)
(out / "a_awb_populations.h").write_text(
    "/* Offline CC/awb_ue_oe.json, A only. No runtime JSON. */\n"
    "#define A_SIDECAR_VALIDATED 1\n"
    "static const unsigned a_populations[256][3] = {\n" +
    "".join("{%du,%du,%du},\n" % (z["sample_count"], z["ue_count"], z["oe_count"]) for z in zones) + "};\n")
print(out)
