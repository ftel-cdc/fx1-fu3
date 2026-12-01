# A RAW: 5-frame AE/AWB + IQ replay, 01/12/2026

**VP diagnostic PASS, with explicit probe hooks. Production components unchanged.**
This is sequential DDR replay, not FPGA/MIPI, zero-gap streaming, AF or physical
sensor-control acceptance. The production path still needs the resident/recycle
issues below resolved before this result can be attributed to it.

## Executed data path

`CC/A_raw_2688x1520_5376.raw` → normalize RAW10-left storage to RAW12 (`>>4`)
→ DDR/CROP (external BGGR 2688×1520, normalized RGGB 2686×1518)
→ native BLC/LSC/BPC/WB/CCM/gamma/EE + CSC → NV12.
Statistics are actual VP AEC/AWB leased readouts, copied/released by the existing
service owner through the unchanged component decoder. A probe wrapper copies
the result into stable diagnostic storage and notifies the application. No
capture evidence/jobs are submitted to the service's automatic compute worker;
the replay application serially calls the handed-off public AE/AWB and IQ APIs.
Manual APPLY uses the same service/core/backend, not another ISP owner/runtime.

The AWB scalar populations come only from the A entry of `CC/awb_ue_oe.json`.
No AEC populations or qualified AWB cell counts are substituted for those data.
All 256 ROI geometries/count bounds and all scalar UE/OE counts were checked
offline against MAS BLC/LSC/BPC arithmetic, including rounding, strict thresholds
and reflected borders. Live AEC global UE/OE then independently matched that
sidecar for every frame: UE=0x10C3BA, OE=0. This is a consistency check, not the
source of the per-ROI AWB counts. `awb_populations_valid=1` on all five calls.

JSON is used only by the offline producer/compiler and fixture generator.
Firmware embeds `.bin` and a validated array, never parses JSON, and links the
existing delivered `libisp_3a.a`. No producer algorithm source is compiled into
the SDK, no header/archive is altered, and no producer/SDK symlink is created.
The host arithmetic oracle is test data validation, not a firmware algorithm.

## Replay package, deliberately separate from board tuning

The handed-off package is 2592×1944 RAW10 RGGB with AWB UE=96. It cannot directly
represent A's active geometry/UE=272. The offline tool copies producer authoring
inputs under `/tmp/fx1-A-algorithms-20261201/producer-inputs`, uses the producer's
normal `tuningc.py` to build separate sensor/tuning binaries, and embeds those
test assets. The SDK distribution binaries and producer source tree are intact.

The test mode describes post-CROP RGGB 2686×1518 RAW12. Its synthetic host-only
timing metadata is not a usable IMX675 register mode; no sensor driver or I2C
command is executed. Input samples remain immutable across all five frames.
Exposure/gain values from AE are reference proposals, never observed sensor
controls. IQ gain uses the fixed reference input controls, not those proposals.

To match the sidecar's measurement domain, all BLC/LSC tuning regions use the old
application profile's pedestal 256, scale 0x11112 and 17×9 mesh. BPC is enabled
with K=77/FLOOR=402. Those upstream settings stay fixed across this experiment;
the remaining authored IQ tuning is retained. This is not an acceptance of the
original handed-off tuning on A. AF has no delivered API; CNF remains disabled
because the delivered ABI lacks MAS GF_EPS. Other disabled authored blocks are
not claimed as enabled/qualified by this run.

An initial fixture used BGGR in the package and exposed a non-RGGB encoding
disagreement: producer `BAYER_IDS` encodes BGGR=1 while public `fpt_3a.h` documents
BGGR=3. Strict IQ init rejected that fixture. The executed package correctly
describes the normalized RGGB statistics raster (code 0), avoiding that mismatch
without changing headers. Non-RGGB binary/library ABI consistency remains a
dependency to audit before using such a native package.

## Results

| Frame | Actual profile | LSC/EE resident | Applied WB R/G/B Q8 | AWB ROIs | Proposed CCT |
|---|---|---|---|---|---|
| 1 | 7 | 1 | 425/256/420 (startup) | 196 | 3277 K |
| 2 | 8 | 2 | 372/256/657 | 196 | 3276 K |
| 3 | 9 | 1 | 372/256/657 | 196 | 3276 K |
| 4 | 10 | 2 | 372/256/657 | 196 | 3276 K |
| 5 | 11 | 1 | 372/256/657 | 196 | 3276 K |

Each AE/AWB result has flags 0x19: REPLAY + LUX_VALID + CCT_VALID; AWB is not held
or unscreened. Five AE/AWB and five feedback IQ resolves succeeded, in addition
to startup IQ resolve. Four subsequent profiles were loaded/confirmed/SEALed and
APPLY was armed before admitting the intended next frame. Identity checks matched
the output and both statistics engines on every frame. The fifth proposal is
computed/logged but has no sixth frame to apply to.

STOP reached the service's authoritative unclaimed/drained state; it was not a
timeout verdict. IDMA read 40,857,600 bytes; ODMA wrote 30,580,110 active bytes;
both have zero errors and zero outstanding transactions. VP exited 0 / RESULT
PASS, host 189.082 s, simulated final timestamp 5,691,333,932,250 ps. These times
include firmware startup, statistics CSR copies, algorithms and archival copy;
they are not ISP throughput or hardware WCET measurements.

Five actual DDR outputs were converted from full-range BT.601 NV12 to RGB PNG,
active 2686×1518, at `/home/hieurose/Neon_fx1/image/A_algorithms_20261201/`:
`frame_01.png` through `frame_05.png`. Frame 1 was archived to separate DDR before
slot 0 reuse; frames 2–5 use the independently retired slots 1/2/3/0. Frames 2–5
are byte-identical: the replay RAW is unchanged and resolved image settings have
stabilized. They were not manufactured by copying one PNG. Plane/PNG hashes and
per-frame checks are in `report.json`; PNG dimensions/decoding were verified.

## Probe hooks and failures retained honestly

1. Resident destination restricted to 1/2, checking software bank pins; selection
   runs inside the existing owner. This avoids the previously isolated VP
   resident-0 ACTIVE_LOAD_REJECT. Real hardware status/locks are never changed.
2. Owner-only wrapper UNSEALs a valid **inactive** bank before queueing reuse,
   only with no CHECK_BUSY, pending APPLY, bank pending or frame reference.
   It retains the hardware's own rejection checks and rejects any TUNE_ERROR.
   Without this, the production queue precheck sees a sealed inactive bank's
   BUSY bit and returns BUSY before reaching its own UNSEAL/load stage.
   Actual transitions: bank 0 `0x7B→0x53`, bank 1 `0x7A→0x2A`, then native
   loader/SEAL/APPLY succeeds. Three UNSEAL operations reused the two banks.
   The unchanged production precheck is still a recycle blocker.
3. Probe waits for actual TUNE_STATUS.PENDING after asynchronous API acceptance.
   Waiting for APPLIED before the next SOF would deadlock; submitting before
   hardware APPLY is armed can legitimately use the old profile. An earlier
   run caught precisely this incorrect probe expectation at frame 2.

Retained logs: `first-attempt.log` / `init-debug.log` (fixture CFA mismatch),
`early-submit-attempt.log` (wrong profile expectation), `apply-busy-attempt.log`
(BUSY was initially treated as a failure), `busy-probe-interrupted.log` (bounded
retry investigation interrupted after no progress; not called drained/PASS).
Only `vp.log` is the completed five-frame acceptance for this **probe**.

## Files and reproduction

Added one test probe (`neon-mdf/tests/camera_hal/fx1_a_algorithm_replay.c`) and two
offline tools (`examples/FX1_ISP_Image/tools/prepare_a_replay.py` and
`validate_a_populations.py`); updated the example CMake with an opt-in target.
Updated progress/evidence and created the five PNGs. No file deleted/moved,
no component/RTOS service/producer change, no commit/push. SHA-256 comparison
of all 352 component files before/after is identical; the package audit also
passes all five exact handed-off artifact hashes. Cross-build passes; existing
RWX LOAD-segment linker warning remains. `git diff --check` passes.

From the workspace root:

```sh
python3 fx1-fu3/examples/FX1_ISP_Image/tools/prepare_a_replay.py \
  --workspace /home/hieurose/Neon_fx1 --output /tmp/fx1-A-algorithms-20261201
cmake -S fx1-fu3/examples/FX1_ISP_Image -B /tmp/fx1-A-algorithms-build -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=/home/hieurose/Neon_fx1/fx1-fu3/neon-mdf/cmake/toolchain/fx1.cmake \
  -DNEON_MDF_TARGET=FX1 -DNEON_MDF_PYTHON3=/usr/bin/python3 \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DFX1_A_REPLAY_ASSETS_DIR=/tmp/fx1-A-algorithms-20261201
cmake --build /tmp/fx1-A-algorithms-build --target fx1_a_algorithm_replay -j4
```

`command.json` contains the exact VP argv, four preloads and ten output dumps.
It uses VP_FX1_V3.0 CDC-VP revision
`2137d7a616f528682b669a27cddd4fdf2f7290fd` and --timeout-ms 30000.
Raw planes and binaries remain in `/tmp/fx1-A-algorithms-20261201/`; logs,
artifact hashes, report, build/prepare evidence are retained here. No broad
host suite was rerun: the focused oracle, package audit, cross-build and VP
case cover this diagnostic-only change.
