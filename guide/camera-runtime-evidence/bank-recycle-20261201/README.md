# SDK bank recycle / APPLY progress — 01/12/2026

**Host PASS; limited VP SDK-recycle PASS. FPGA/production acceptance not run.**
The existing working tree already contained the full runtime/feedback implementation
and A replay evidence. This change preserves that work; `changes.patch` is relative
to the files at entry to this task, rather than repository HEAD. No commit/push.

## Cause and ownership rules

MAS v1.07 §9.7 (381–382), §9.9.1 (384–385), §6.9.4.1 (79–80) and the
CSR workbook TUNE_CMD 0x801C / TUNE_STATUS 0x8020 were read locally.
BANKx_BUSY includes **sealed**, independently of pending or frame references.
The SDK queue rejected this bit before its UNSEAL path, making a retired sealed
bank permanently unavailable. The historical VP `0x7B→0x53` / `0x7A→0x2A`
UNSEAL transitions agree with the CSR; they are not evidence of a VP BUSY bug.

The target is the opposite of hardware ACTIVE_BANK when ACTIVE_VALID is set.
Queue and mutation-time checks reject active, global pending, target pending,
target referenced and CHECK_BUSY. BUSY without a seal remains blocked. A seal
alone permits the native UNSEAL command; no status/error readback is fabricated.

## FSM and payload lifetime

Queue acceptance → recheck target → UNSEAL if sealed → wait CHECK_BUSY clear,
check TUNE_ERROR and require VALID/BUSY clear → release **only this bank's**
software resident reservation → INIT → scalar load → bounded table load/readback
and confirmation → SEAL → wait CHECK_BUSY clear, check error/VALID → recheck
EXACT target → hardware APPLY → acceptance evidence → wait activation → verify
bank/ID and publish actual ID/frame. A scalar allocation BUSY retry resumes the
scalar stage instead of repeating INIT. Existing table checks/confirmations remain.

UNSEAL error or ineffective readback preserves the software pin and never reaches
INIT. Other banks' pins remain intact. Bank reservations are not a replacement for
hardware live resident references: UNSEAL is only legal with no bank frame reference,
and the hardware loaders still reject active/pinned resident destinations. Last-local-
SOF resident status is not treated as a permanent allocator prohibition. Production
allocation still considers resident **0**; MAS explicitly allows the first load there.
The separate VP resident-0 ACTIVE_LOAD_REJECT is not worked around in production.
Startup now clears bank reservations only after authoritative recovery/quiescence
and confirmed profile-mode exit, rather than when requesting DMA recovery.

RAM payload borrowing/pool rules remain in force through BUSY/retry, STOP and
recovery. Timeout neither drains nor releases pending payload or hardware ownership.
The added late-EXACT test verifies the transaction faults without emitting APPLY,
retains its payload through timeout, and releases only on authoritative STOP drain.
NEXT remains next *admitted* SOF after hardware arm; EXACT never silently becomes
NEXT. STREAM admission is not serialized behind software preparation: old-profile
frames can be admitted, and output/statistics/controls use actual frame/profile
identity. Existing stream, history and feedback tests remain enabled.

## API and callers

API `PENDING` still means accepted. SDK status adds `profile_progress`, `profile_id`,
`profile_serial`, `profile_applied_frame`:

| Progress | Evidence / caller action |
|---|---|
| PREPARING | Accepted transaction; may still load/validate/SEAL |
| ARMED | Owner observed successful hardware APPLY acceptance; SOF may still be needed |
| APPLIED | Bank and ID verified; actual activation frame is valid |
| DRAINED | An unresolved borrow ended on authoritative drain; no inferred activation/cancellation |
| NONE | No accepted transaction, including unsupported startup rollback |

Fault/timeout preserves last progress evidence; check `last_error` and lifecycle.
The existing backend observation gains APPLY_ARMED. No backend vtable/layout or
handed-off `fpt_3a.h`, `fpt_iq.h`, archive or production `.bin` changes. SDK status
layout changes require rebuilding SDK/service callers. Core APIs remain owner-only;
FreeRTOS replies and cached status use the existing queues/critical sections.
No caller needs MMIO or unsynchronized backend fields to determine APPLY progress.

Both DDR probes (`fx1_a_algorithm_replay.c`, `fx1_iq_loader_probe.c`) wait for API
ARMED before the next submission; they do not wait for APPLIED before providing
its SOF. A replay no longer overrides backend `apply`, contains no UNSEAL command,
and delegates all recycling to the actual component. The owner-only resident 1/2
constraint and leased-statistics copy remain explicitly diagnostic hooks.

## Verification

Five focused suites, **3937 checks, zero failures** (`host.log`): backend 578,
session 547, FreeRTOS service 2489, profile ownership 220, pipeline 103.
Added cases cover both sealed banks, four replacements/three native UNSEALs,
active/pending/reference/CHECK_BUSY protection, mutation-time changes, rejected
and ineffective UNSEAL, pin preservation and release, accepted/armed/applied status,
service reply publication, and late EXACT/timeout/STOP lifetime.
ASan+UBSan: backend and service, **3067 checks**, zero failures
(`sanitizers.log`); leak detection disabled, no LSan claim. No unrelated full suite.

`package-audit.log`: all five exact handoff hashes PASS, one archive, no legacy
owner/algorithm-source import/runtime JSON dependency. `cross-build.log` and
`cross-callers.log`: RV32 build of replay, native IQ probe, image example, IRQ port
probe and real-package probe PASS. Existing RWX LOAD linker warning remains.
The extra probes were cross-built, not executed in this acceptance run.
`prepare.log`: fresh offline producer fixture and MAS BLC/LSC/BPC oracle match
**256/256 ROI** sidecar populations. `fixture-hashes.json` proves its binaries,
normalized RAW and population header match the assets actually used in VP.

`vp.log`, `vp-exit.json`, `command.json`, `traffic.txt`, `report.json`:

- Real delivered AE/AWB and IQ archive; five actual leased AEC/AWB results.
- Frames 1–5 match profiles 7–11 in output **and** statistics; 196 valid AWB ROIs,
  flags 0x19 and populations_valid=1 throughout. UE=0x10C3BA, OE=0 on every frame.
- Four ARMED notifications before the intended next SOF; residents 1/2/1/2/1.
  Banks 0/1/0/1/0 recycle through the native FSM. No UNSEAL probe hook.
- STOP reaches authoritative unclaimed/drained state; VP exits 0 / RESULT PASS.
- IDMA 40,857,600 read bytes; ODMA 30,580,110 write bytes; both zero errors and
  zero outstanding transactions. Host 188.647 s; simulated 5,710,619,572,250 ps.
  These are this run's totals, not throughput, WCET or FPGA timing proof.
- Five independent output dumps exported to full-range BT.601 RGB PNG,
  2686×1518, `image/A_bank_recycle_20261201/frame_01.png` … `frame_05.png`.
  Existing images untouched; frame 1 archived before slot 0 reuse. Dimensions,
  decoding, plane and PNG hashes checked by `export_results.py`.

This is sequential DDR replay with the previously documented test fixture/domain,
fixed reference sensor controls, no automatic compute jobs and resident 1/2 hook.
It proves SDK recycling with a VP limitation; it does **not** qualify production
resident 0, FPGA/MIPI, AF, CNF, sensor effectiveness, zero-gap stream or full M0–M7.
No VP/model component or producer algorithm was changed.

## Reproduce

Host build: from `neon-mdf/tests/camera_hal`, use `make BUILD=/tmp/fx1-recycle-host`
with the five explicit executable targets listed in `host.log`; execute those targets.
Sanitizers use `CC='gcc -fsanitize=address,undefined -fno-sanitize-recover=all'`
and `ASAN_OPTIONS=detect_leaks=0` for the two named suites.
Replay build follows the earlier A evidence README, with the updated source and
`FX1_A_REPLAY_ASSETS_DIR=/tmp/fx1-A-algorithms-20261201`.
Enable `FX1_CAMERA_IRQ_PORT_PROBE=ON` to cross-build the additional probe targets.
Run the argv in `command.json`, capturing stdout/stderr to `vp.log`; dumps go to
`/tmp/fx1-bank-recycle-vp`. `export_results.py` validates the logs/dumps and exports
PNGs, refusing to overwrite its image directory. Offline assets and raw dumps
remain in `/tmp`; checked logs/hashes and the PNGs are retained in the workspace.

`changed-files.txt` lists the exact files changed during this task. No file was
removed/moved; only the probe's UNSEAL function/override was removed from source.
