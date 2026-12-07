# Camera runtime — core ABI 4, service/status ABI 2, 02/12/2026

Production có một session core, một FreeRTOS camera service và một owner toàn pipeline sensor–CSI–ISP.
Không còn API/service orchestration compatibility hoặc simulation trong firmware.
Tình trạng nghiệm thu và dependencies: [FX1_CAMERA_RUNTIME_PROGRESS.md](../../../guide/FX1_CAMERA_RUNTIME_PROGRESS.md).

## IMX274/native ISP — 02/12/2026

Receiver chỉ còn một luồng IMX274/native ISP. Đã bỏ nhánh fallback, Kconfig chọn
native/FPT, public FPT headers, distribution archive, tuning IMX675, sensor sketch
IMX675 và các probes/fixtures chỉ phục vụ ABI cũ. `isp_3a_adapter.c` và
`isp_iq_adapter.c` gọi native APIs trực tiếp; không có shim `fpt_*`.
Hai `.bin` vẫn mang tên `fpt.*` theo format artifacts public của producer;
đó không phải FPT wrapper hoặc một lựa chọn luồng khác.

Native headers và binaries là bản copy nội bộ receiver:

```text
algorithms/isp_3a/include/isp/
  isp_bin.h
  isp_types.h
  isp_3a.h
  isp_iq_setting.h
  isp_iq_interpolation.h
algorithms/isp_3a/lib/fx1/
  libisp_3a.a
  libisp_iq.a
  libisp_sdk.a
tuning/imx274/
  fpt.sensormodule.sony_imx274.bin
  fpt.tuned.sony_imx274.bin
```

Bộ handoff hiện tại được rebuild từ `/home/ISP/hieudt101/isp-rtos-sdk_2_12`,
tuning lấy tại `tuning/imx274_demo`; BPC bật với ngưỡng 256/160. Firmware archives
sử dụng `rv32imc_zicsr_zifencei`, ABI `ilp32` soft-float. Package, archive, headers
và source cho host tests được copy vật lý vào component; provenance và SHA-256
ở `SOURCES.json` và `PROVENANCE.json`. Không có dependency build tới cây SDK.

App `examples/FX1_ISP_FPGA_UART/Makefile.native` dùng headers/source test từ
`algorithms/isp_3a`, link trực tiếp ba archive trong `algorithms/isp_3a/lib/fx1`
và nhúng package từ `tuning/imx274`. Link map và audit kiểm tra đúng các đường dẫn
component này; app không dùng bản `native_sdk` riêng nữa.

SHA-256 của firmware handoff:

| File | SHA-256 |
|---|---|
| `libisp_3a.a` | `adce116543cf769e52da80908de9b663961c6530753ce509af5d873b7ff02a54` |
| `libisp_iq.a` | `17470e92111a4d2b15002982acec5e7d506b75d77017a17b9bd46dfdee6e2676` |
| `libisp_sdk.a` | `1bf4ebc3a279fdb53c50b0b24f9c2fe0fc70a874ba42df9e0c495e564ec4e3db` |
| `fpt.sensormodule.sony_imx274.bin` | `2d27aa99ea29d1fb71584c1b6d398443614dbdef5e455405ee637200523bdef5` |
| `fpt.tuned.sony_imx274.bin` | `ac5b84e91285d672f8a825651d8f6f4202c247f10991c234a4be6ec9b8ac8d44` |

`python3 neon-mdf/tests/camera_hal/tools/audit_native_isp.py` kiểm include closure,
receiver-local paths, mọi ELF member/ISA/ABI/symbols và in hashes (kể cả headers).
CMake chạy audit lúc configure và trước build, từ chối host/thin/FPT archives.
Normal archive extraction theo dependency `sdk → 3a → iq`; link map đã xác nhận
SDK chỉ lấy `isp_bin.c.obj`, không lấy `isp_sdk.c`, managers hoặc HAL.

Bảng mapping đủ 16 blocks:

| Block | Resolver → receiver payload |
|---|---|
| IFMT | Fixed rev2/24 bytes → depth/CFA/geometry/packing/stride/crop/orientation validation |
| LSC | `isp_iq_lsc_setting/coefficient` → enable, mesh geometry, strength, R/Gr/Gb/B gains |
| BPC | `isp_iq_bpc_setting` → enable, six thresholds, owned LE factory coordinates |
| WB | Fixed rev1/8 bytes → authored enable/startup gains; native frame-setting gains when appropriate |
| DG | Fixed rev1/4 bytes → enable/gain, no AE-proposed DG injection |
| Demosaic | Fixed rev2/8 bytes → geometry and encoded green/RB margins |
| Gamma | `isp_iq_gamma_setting` → shared 256-entry curve |
| CSC | Fixed rev2/24 bytes → explicit standard, signed brightness/chroma coefficients, look/range |
| GTM | Fixed rev2/137 bytes → enable/manual/key/LWHITE/ROI and 65 ratios |
| CNF | `isp_iq_cnf_setting` → thresholds/blend; enabled remains UNSUPPORTED (GF_EPS gap) |
| Resizer | Fixed rev1/7 bytes → input geometry/update/bypass; enabled scaling UNSUPPORTED |
| Output | Fixed rev2/12 bytes → NV12, geometry and Y/UV strides |
| BLC | `isp_iq_frame_setting_with_triggers` → enable/pedestal/offsets/scales |
| CCM | Same native frame-setting API → matrix/offsets, no struct cast |
| 2DNR | `isp_iq_noise_setting` → mode/median/variance/subbands/blend/curve |
| EE | `isp_iq_sharpness_setting` → flags, coefficients, radial geometry and all LUTs |

`neon_isp_package_open()` trong 3A adapter dùng `isp_bin_open()` và
`isp_package_decode()` cho cả hai adapters. Native decoder sở hữu container/CRC,
bounds/binding và typed blocks; IQ đọc fixed block views theo schema public, kiểm
revision/size/reserved/enums/ranges, signed LE và geometry. Không JSON runtime hoặc
private decoder. Chỉ nhận sensor 274/mode 0, fixed focus, schema 4/5, RAW10 RGGB,
4 lanes/VC0. Active IQ/statistics dùng `neon_isp_active_geometry()`. STREAM dùng
1920×1080 từ board header; DDR diagnostic giữ geometry riêng 2688×1520 mặc định.
Package thật đã decode và resolve thành công: đủ 16 blocks, CNF/DG/GTM disabled;
receiver giữ nguyên các setting này. Enabled CNF vẫn UNSUPPORTED do thiếu GF_EPS.

Native startup/stateful AE/AWB chạy sau preflight identity/generation/epoch,
effective-control proof, grids/domain/populations/histogram. RAW12 sums chuyển về
native normalized 8-bit domain; không shift RAW10 input. Frame modulo-32 extend
thành sequence 64-bit cho temporal AWB. Thiếu scalar AWB populations cùng frame
thì WB held, CCT invalid; không dùng startup CCT làm measured trigger. IQ gain là
measured gain, không phải sensor proposal chưa effective.

Temporal commit: lỗi preflight giữ history. Sau stateful calls, frame consumed
một lần; IQ lỗi/completion stale không rewind hoặc compute lại frame. Run mới
reset histories trên compute worker. Owner giữ active compute borrow qua STOP,
fault và expiry tới worker return; scratch IQ release rõ ràng. Binaries/views,
package và full profile không đi qua queue/local stack.

Contracts: `neon_isp_3a_*`, `neon_isp_iq_*`, workspace size/alignment APIs;
config ABI 2. Receiver-owned `fx1_isp_iq_payload_t` ở `fx1_isp_profile.h`, không
phụ thuộc FPT. Profile layout giữ nguyên nên `FX1_ISP_PROFILE_ABI=2`, core/session
ABI 4 và service/status ABI 2 không đổi; mọi caller đã migrate, cần rebuild.

Số đo từ compiler RV32 và được probe VP xác nhận:

| Object | Bytes | Alignment |
|---|---:|---:|
| Decoded package | 14680 | 8 |
| 3A workspace | 45728 | 8 |
| IQ workspace | 15616 | 8 |
| Receiver profile | 21820 | 4 |
| Compute job / result | 112 / 168 | — |
| Pipeline | 505912 | — |

Kiểm chứng (không chạy full camera suite):

- Artifact/header closure + mọi ELF/ISA/ABI/symbol/hash preflight: PASS.
- Real native host execution + immutable IMX274 bins: PASS, không dùng fixture algorithms.
- Real native RV32 execution trên VP, không bật camera: PASS. Probe kiểm full
  profile, preflight/temporal-once, IQ error, AWB held/CCT invalid, duplicate/wrap,
  wrong mode/truncated package và in sizes/alignment. Đây là synthetic stats.
- Targeted host orchestration fixtures: pipeline 127, lifecycle 2014,
  backend/profile 585 checks, tất cả 0 failures. Fixture mới ở receiver adapter
  boundary, không giả FPT ABI và không được link vào firmware.
- STREAM, native probe và DDR cross compile/link: PASS, native archives. SDK
  link map chỉ extract decoder; không có FPT symbols/SDK lifecycle/managers.
- Linker vẫn có warning LOAD segment RWX từ linker layout hiện có.
- FPGA/sensor/frame feedback thực: chưa nghiệm thu.

Build `fx1_native_isp_probe` từ STREAM example; không có selector native/FPT.
Host execution dùng cùng probe với logging host: `make native-test
NATIVE_HOST_LIB_DIR=<local-native-host-handoff>` tại `neon-mdf/tests/camera_hal`.
Host handoff phải là bộ archives native host riêng; không dùng nó cho firmware.
Target test không có dependency/copy/include sang producer.

`board_missing.c` vẫn UNSUPPORTED. Cần sensor port verified, INCK 24 MHz,
VC0/4 lanes/~30 fps, lane rate XML 1.44 Gb/s và capture/effective controls proof.
PHY timers tied 1.5 Gb/s chưa chứng minh đúng ở 1.44 Gb/s; không tự thêm register
sequence. Tuning hiện là host-reference/example, chưa product calibration.

## Streaming và ownership

`neon_isp_session_config_t` chọn `source=DDR/STREAM` và `input_policy=PAD/CROP`.
WIDTH/HEIGHT là external geometry; `neon_isp_active_geometry()` tính domain active
cho output/stats/IQ theo MAS. FPGA có INPUT_PAD và handoff CSI 16-bit/mẫu; stream PAD
vẫn không có IDMA trailing-row replay. Cấu hình native RAW10/12, Linear, CH0 NV12.

DDR dùng inputs[4] unpacked LE16 và outputs[4] Y/UV độc lập. STREAM để inputs[] và
raw_stride bằng zero, không gọi SUBMIT; output input_slot=NO_INPUT_SLOT,
request_serial=0. SEL=1 vẫn enable IDMA_EN, chỉ không đọc RAW DDR/VALID. Tag là stream
sequence và admission_timestamp là ISP clock, không tự gán capture time/effective
sensor identity. Probe capability theo feature dùng và kiểm active geometry readback
trước FREE/input enable. Không âm thầm đổi PAD thành CROP.

CSI chọn `NEON_CSI_OUTPUT_STREAM`, UNPACKED16 right aligned, zero extended native
RAW10/12; không shift RAW10, không DMA buffers hoặc metadata DDR. Service derive
W/H/depth từ `session.stream`, TPG CFA cũng dùng stream.bayer_pattern.
`neon_camera_freertos_config_t.source` bắt buộc với STREAM; DDR bỏ qua descriptor,
không bind/configure CSI và vẫn build khi tắt CONFIG_NEON_MDF_DRIVER_CSI.

Service ABI 2 (`NEON_CAMERA_FREERTOS_ABI`) thêm `neon_camera_source_config_t` và
STATUS ABI 2 (`NEON_CAMERA_STATUS_ABI`) thêm `status.pipeline`; rebuild toàn bộ
callers theo header mới. Driver/session ABI 4 và chữ ký driver không đổi. Config
source được copy lúc create, callbacks/user và resources phải sống cùng worker.
Sensor `validate` là pure mode check; `prepare(user, stream, initial)` chọn mode,
đặt standby/LP-11 và startup controls, `start(user)` chỉ stream-on, `stop(user)`
idempotent kể cả partial prepare. Initial chỉ có khi pipeline đã prepared, ngược
lại là NULL để board dùng startup đã qualified. Không dùng sensor review sketches.
Callbacks nguồn là bounded synchronous task-context; OK phải chứng minh hoàn tất.
Prepare/start không được trả PENDING để giả hoàn tất. Stop có thể trả BUSY/PENDING
và được retry tới deadline; lỗi terminal cần STOP mailbox mới để retry cleanup.

START owner: prepare sensor → configure PHY/CSI bằng driver → START ISP → đợi
`hardware.ingress_ready` → CSI start → sensor stream-on → confirm_link tới deadline
→ baseline APPLIED và output retirement đầu → pipeline RUNNING. TPG cũng chỉ phát
sau ingress_ready. Không đợi profile active trước SOF. Startup AE/AWB/IQ resolve
vẫn dùng prepare/feedback hiện có; không thêm thuật toán hoặc task điều phối.

`status.state` vẫn là core ISP; `status.pipeline.phase` mới là lifecycle STREAM.
Pipeline có PREPARING, WAIT_INGRESS, LINK, FIRST_FRAME, RUNNING, STOPPING, FAULTED,
STOPPED; DDR không sử dụng field phase. PREPARING chạy đồng bộ trong START command,
client thường chỉ nhận snapshot sau khi prepare trả về. `pipeline.error/fault_phase`
giữ lỗi gốc tới START mới; `cleanup_error` giữ kết quả cleanup gần nhất, STOP retry
không xóa lỗi gốc. STOPPED chỉ chứng minh cleanup hoàn tất, không xóa báo lỗi cũ.
Source snapshots/counters/events là diagnostics, không cấp capture/effective validity.
CSI errors làm quarantine cả generation; output held vẫn phải RETURN để drain.

STOP mailbox ưu tiên ở đầu owner turn và giữa các operation: cancel feedback/jobs,
yêu cầu ISP recovery trước khi dừng sensor/CSI, pump authoritative drain, giữ mọi
consumer lease/active compute borrow. Source cũng giữ release hold hiện có của core
cho tới cleanup; public compute_pending chỉ phản ánh compute thật. Không reset CSI
riêng hoặc gọi neon_csi_recover(STREAM). Cleanup fail/timeout giữ source/ISP claim
cần thiết, chặn START và cho STOP retry. ISR ISP vẫn gate/notify; owner poll CSI cùng
budget, masks CSI bằng zero qua driver nên không có IRQ CSI cần attach/detach.
API platform hiện thiếu ISR-safe CSI gate; bật IRQ sau này cần port phù hợp.

Deadlines riêng prepare/link/first-frame/source-stop lấy từ descriptor (tick budget
1..half range, >= poll_ticks). WAIT_INGRESS, profile, request/context và drain dùng
`timeout_ticks`. Khi RUNNING, frame_count không tiến triển trong timeout_ticks gây
source idle fault; đó chỉ là watchdog liveness, không phải capture mapping hoặc
session timeout. Progress chỉ gia hạn idle watchdog, không gia hạn work đang kẹt.
CSI configure/start/stop có poll đồng bộ hữu hạn; prepare budget đo elapsed sau call,
không thể ngắt call đang chạy. Board phải đo WCET và chọn budget đáp ứng STOP latency.
Các driver không chứng minh pixel/timing FPGA; PHY hiện có timer tied ở 1500 Mb/s
khi không có CSR được board xác minh, cần board/FPGA xác nhận wiring/timers/rate.

DDR diagnostic lifecycle:

START một lần → SUBMIT/SUBMIT_BATCH nhiều lần → ACQUIRE/RETURN/RETURN_BATCH → STOP.
Batch input được preflight toàn bộ trước cache/metadata và một W1S VALID. Output
được cache-prepare/arm riêng khi baseline pending và geometry hợp lệ. DMA giữ enable.
Poll đọc DONE và trả tối đa bốn completion cùng lượt, theo output rotation. Input
được tương quan theo request serial/thứ tự được MAS bảo đảm và metadata tag thật;
không dùng output slot làm input slot hoặc tag làm ingress ID.

Input chỉ tái sử dụng sau successful retirement hoặc authoritative recovery/drain.
Đây là policy bảo thủ; chưa trả input sớm chỉ nhờ VALID clear. Bốn hardware contexts,
bốn input/output slots và tám request/result records là các tài nguyên khác nhau.
Không skip head chưa sẵn sàng. Input/output thiếu resource tạo backpressure, không
lặp ảnh, overwrite consumer hoặc tăng queue vô hạn.

Mỗi accepted request có terminal result qua `neon_camera_session_collect_request`
(service: `NEON_CAMERA_CMD_COLLECT_REQUEST`), kể cả STOP cancellation/fault.
Collect mọi result; đủ tám records chưa collect thì SUBMIT trả BUSY. Restart bị từ
chối khi còn terminal result. Lease output có generation + serial + slot; double/stale
return bị từ chối. Batch return kiểm tra mọi lease trước một W1C DONE, cache prepare
và một W1S FREE; STOP/fault không rearm. ARMED trong core là reservation cho backend,
không khẳng định hardware đã claim output.

Capture time có validity riêng. FX1 chỉ nhận timestamp thật trong timebase
`NEON_ISP_TIMEBASE_CORE_COUNTER`; replay không biết capture time để invalid, không
đọc FRAME_COUNTER lúc submit rồi gọi đó là capture. SOF→EOF là span output modulo
2^32, không phải capture latency.

## Profile và lifetime

Baseline được copy từ config ở mỗi START; baseline source phải còn sống cho START
sau hoặc được thay bằng reconfigure. APPLY copy payload vào pool cố định. Payload
queued cho worker phải sống tới command reply; accepted command dùng bản copy RAM.
Pool staging có 2 slots × 24576 bytes, chứa native profile gồm output `fx1_isp_iq_payload_t`
và cấu hình statistics. Hai slot giữ active/pending; output và history chỉ giữ
profile serial, ID, target/applied frame và controls, không pin payload. API copy
nguyên payload từ frame history đã bỏ; dùng `neon_camera_session_history` lấy metadata.
Serial phân biệt những lần áp dụng dùng lại cùng profile ID. Association dùng activation
thật và watermark retirement modulo, không đọc current ACTIVE_ID để gán cho frame cũ.

Compute có một output scratch IQ riêng (21784 bytes trên RV32), chỉ worker ghi.
Một IQ job được dispatch tại một thời điểm; borrow serial chặn ghi đè cho tới khi
owner đã copy vào staging hoặc hủy sau khi worker trả về. Không đưa struct 22 KiB
vào queue hoặc stack. Binaries, hai algorithm workspaces, scratch, staging và hardware
bank/table/resident references có lifetime riêng. Timeout không giải phóng borrow.
`APPLIED` giữ active cho association; thay profile hoặc authoritative DRAINED trả pin.
RETURN/eviction ảnh không giữ hay giải phóng payload nữa.

## Statistics và thuật toán

Driver `fx1_isp_stats.c` cung cấp AEC/AWB/AF RAM snapshots: capability check, READY
acquire, leased identity/geometry, indexed LO→HI, wide sums/counts, RELEASE trước
trả về. Không đọc live grid, không ACK event thay release, không chiếm lease có sẵn.

`neon_camera_stats.h` cung cấp pool RAM bốn snapshots. BUILDING chưa được consumer
thấy; publish kiểm tra frame/profile và context riêng từng engine. Pool đầy trả BUSY;
engine thiếu không trở thành complete. Recovery invalidates queued work, giữ storage
của algorithm-held snapshot tới return. Adapter kiểm tra generation/epoch và temporal
update một lần/frame, kể cả modulo wrap.

`neon_camera_3a.h`/`algorithms/isp_3a_adapter.c` map units/evidence và gọi native
startup/stateful APIs. Cả sensor/tuning binaries phải sống tới reset; native decoder
validate format/binding/mode. Thiếu scalar AWB populations thì giữ WB held/CCT invalid;
không bịa UE/OE từ AEC hoặc qualified cell counts.

`camera_controls.c` phân biệt proposed, accepted/rejected và observed effective theo
source sequence; successful I2C không cấp effective validity. Đây là tracking module,
chưa là sensor/lens driver được nghiệm thu. Sensor sketches chuyển tới `driver/sensor`
và không được link/chọn bởi production build.

`neon_camera_jobs.h`/`camera_jobs.c` nối bounded assembly vào một compute worker của
cùng service. Caller cấp pipeline storage, immutable .bin và aligned workspace; create
kiểm geometry/native depth/CFA/workspace và cấm replay override cho STREAM. Khi
stats_capture_mask được chọn, service bắt buộc có pipeline resources tương ứng.
Backend copy/release một result bank mỗi pump; engine khác và STOP vẫn discard/drain.

Pool 4 snapshots, 2 job reservations và 2 proposals, 8 capture evidence records có
expiry. Owner nhận `CAPTURE_EVIDENCE` từ source đã qualified: frame/profile/context
mapping, source sequence, controls thực sự effective và capture validity. Thiếu proof
không chạy compute. Command `COLLECT_PROPOSAL` trả result/flags/provenance của .a;
với AE-only manual mode proposal không tự trở thành sensor command hoặc effective control. Chỉ compute worker
truy cập adapter/workspace khi chạy. Serial/generation/recovery/run chống stale work;
STOP cancel queued jobs và giữ active snapshot/claim tới worker trả result. Không free
bins/workspace khi service worker còn sống; reset/reconfigure cần hết mọi job/borrow.

## IQ và phản hồi tự động

`algorithms/isp_iq_adapter.c` gọi public native selectors/coefficient APIs và map
fixed settings từ public block views; không copy thuật toán vào receiver. `neon_camera_pipeline_prepare` chạy trước worker, kiểm mode
nghiêm ngặt, init AE/AWB/IQ và resolve startup. Gain/WB startup lấy từ `neon_isp_3a_info_t`;
không giả Lux từ exposure index hay luma target. Khi có snapshot hợp lệ, compute gọi
AE/AWB rồi IQ: gain là measured gain, Lux/CCT chỉ set validity theo result flags.

`camera_feedback.c` tiêu thụ kết quả trong owner, ghi nhận sensor proposal/acceptance
qua board transport và stage native IQ profile. Sensor observation độc lập mới cấp
validity effective; I2C OK không làm việc đó. WB/ISP DG được gán theo profile serial
của frame, trước khi gọi board capture provider; provider chỉ bổ sung exposure/gain
sensor có proof và mapping source sequence. Journal 14 records nhỏ giữ metadata
WB/DG/context và IQ source frame/gain/Lux/CCT/validity, không chứa payload/LUT.
Profile mới giữ đúng measured gain của source, không dùng proposed sensor gain
chưa có proof. Nếu IQ output giống active profile thì không reload/APPLY vô ích;
`feedback_unchanged` đếm các lần resolve đó. History được cập nhật khi evidence đến, vì vậy
validity trong bản frame đã acquire sớm có thể chưa đầy đủ.

Service có `feedback != NULL` sẽ tự APPLY; manual APPLY/CAPTURE_EVIDENCE/
COLLECT_PROPOSAL bị từ chối để tránh hai orchestrator. IQ workspace trong service
bắt buộc có feedback consumer. Primitive pipeline vẫn có collect/release_iq cho owner;
borrow không được bỏ quên khi STOP. Port callbacks là transport/evidence, không phải
callback thay thuật toán. Chúng phải bounded, nonblocking và sống cùng service.

`fx1_isp_profile.h` là contract native duy nhất, thay scalar ABI cũ. Driver kiểm toàn
bộ profile trước MMIO. Loader tách scalar và table, mỗi lượt tối đa 64 entries;
readback/confirmation rồi SEAL/APPLY. LSC shared geometry chỉ đổi lúc stopped/legacy;
resident được quản lý theo cả sealed-bank pin và in-flight bank protection. Gamma,
NR, factory BPC, GTM manual, LSC và EE có quy tắc nạp riêng. Không dùng legacy
orchestration/helper yêu cầu legacy để nạp profile mode.

CNF enabled bị từ chối: public IQ ABI hiện chỉ có thresholds cũ, không có MAS
`CNF_GF_EPS`. Package stride khác input raster/DDR stride hoặc Y/UV DMA strides bị từ chối.
Resizer/crop/rotation/packed input ngoài contract CH0 fixed geometry
cũng bị từ chối; không đổi geometry từ algorithm proposal. AF algorithm chưa export.
AWB ROI UE/OE chưa có đầy đủ trong hardware readout nên vẫn giữ library held;
không tiêm counts từ JSON/qualified counts. Các dependency này chưa nghiệm thu.

Example FPGA: `examples/FX1_CAMERA_STREAM`, dùng cùng service và direct-stream PAD
16-bit samples. Cần `FX1_CAMERA_BOARD_SOURCE` cung cấp CSI/sensor mode, output spans,
AE bounds và capture/effective-control proof đã xác minh. Default báo BLOCKED trước
khi start camera; review-only sensor sketches không được link. Package duy nhất là IMX274
1920×1080 RAW10 RGGB, mode 0; không bỏ qua strict init.

## STOP, IRQ và kiểm chứng

ISR chỉ gate IP, fence và notify. Owner snapshot trước serviced W1C, rearm/recheck
và bounded polling/commands. Deadline thuộc từng DDR request/direct-stream context, profile transaction và STOP;
notification/frame khác không gia hạn công việc kẹt; stream dài không dùng deadline phiên.
STOP có mailbox riêng, ngừng input, yêu cầu safe DMA recovery kể cả output head bị giữ,
copy stable abort records và giữ successful DONE. Timeout giữ claim; chỉ authoritative
DRAINED cùng việc trả mọi READY/CONSUMER output và active compute borrows mới cho detach/release claim.

Host entry: `make -C neon-mdf/tests/camera_hal test` từ gốc SDK. Test model cũ chỉ ở
`tests/camera_hal/host/model`, giữ property coverage, không chứng minh MAS datapath.
Real RV32 archive probe đã kiểm synthetic adapter và pipeline jobs; probe IQ kiểm
khởi tạo, resolve baseline/trigger và reset bằng API bàn giao. FPGA là nghiệm thu chính;
VP không là prerequisite. Chưa có pixel/timing/cache/WCET/board evidence.
