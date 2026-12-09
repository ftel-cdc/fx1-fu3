# Camera runtime — core ABI 4, service/status ABI 2, 02/12/2026

Production có một session core, một FreeRTOS camera service và một owner toàn pipeline sensor–CSI–ISP.
Không còn API/service orchestration compatibility hoặc simulation trong firmware.
Tình trạng nghiệm thu và dependencies: [FX1_CAMERA_RUNTIME_PROGRESS.md](../../../guide/FX1_CAMERA_RUNTIME_PROGRESS.md).

## IMX274/native ISP — 09/12/2026

Nguồn 3A/IQ duy nhất để chỉnh sửa: `/home/ISP/hieudt101/isp-rtos-sdk_2_12`.
Component giữ snapshot vật lý đủ dùng, không có Makefile/build/build_info cục bộ:

- `algorithms/isp_3a/algorithms/3a/`: aec.c, awb.c, stats.c.
- `algorithms/isp_3a/algorithms/`: iq.c, iq_interpolation.c; `core/isp_bin.c`.
- `algorithms/isp_3a/include/isp/`: đúng 7 header cần cho firmware/host tests.
- `algorithms/isp_3a/lib/fx1/`: libisp_sdk.a, libisp_3a.a, libisp_iq.a.
- `tuning/imx274/`: hai binary fpt.*.sony_imx274.bin và imx274_demo.manifest.json.
- `SOURCES.json`: 19 bản ghi source path (tương đối SDK), copy path và SHA256.

Không giữ HAL/FTEL/sensor headers, af.c, SDK lifecycle/manager source hoặc
PROVENANCE.json lịch sử. Các source/header trên được copy từ SDK, không phát
triển thuật toán tại receiver. src/, include/ và hai adapter là code runtime
riêng và được giữ nguyên. Firmware link RV32IMC + Zicsr/Zifencei ILP32 soft-float;
host tests compile bản C copy trong receiver.

```sh
python3 /home/ISP/hieudt101/build_isp.py full --test --timing-mode 1
python3 /home/ISP/hieudt101/build_isp.py native --test --timing-mode 1
```

`full` build SDK và packages từ JSON hiện tại, copy đúng allowlist rồi build/test
native. `native` chỉ build/test application từ handoff sẵn có. Bỏ --test để chỉ
build/audit; mode mặc định 1. Script chỉ dùng stdlib, chọn camera project JSON
trực tiếp, không cần PyYAML. Object SDK nằm ở SDK/out/imx274-fx1-softfloat;
receiver không chứa .o/.d hoặc build intermediates. Cuối lệnh in mọi artifact,
size và SHA256. Không dùng header/source trực tiếp từ SDK khi build native.

Native UART: `examples/FX1_ISP_FPGA_UART/Makefile` link ba archives receiver và
nhúng hai packages receiver. Các API IQ bổ sung đã đồng bộ về SDK, nên `full`
không làm mất tính năng sáu khối mới. Driver profile ABI hiện là 4. Chi tiết
16/16 JSON, semantics GTM/CNF và startup LSC được ghi trong
[UART report](../../../../examples/FX1_ISP_FPGA_UART/NATIVE_REPORT.md).

`audit_native_isp.py` kiểm physical files/hash, header closure và mọi ELF
member/ISA/ABI/exported API; CMake chạy audit lúc configure và trước build.
`audit_layout.py` của UART kiểm sạch cây receiver và ranh giới dependency.
Không còn metadata build hoặc thông tin hash cố định lặp lại trong README.

Kiểm chứng sau handoff: full --test và native --test PASS (9 C executables,
15 Python tests mỗi lệnh); camera_hal test PASS 11 suites/7.052 checks. Tuning
vẫn là host-reference/example; chưa có nghiệm thu FPGA/sensor/pixel/timing mới.
Các mô tả service/ownership dưới đây áp dụng cho camera runtime chung, tách biệt
với polling owner/I2C của UART example.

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

Service IQ adapter vẫn từ chối CNF enabled vì tuning legacy không chứa MAS
`CNF_GF_EPS`; UART example cung cấp explicit MAS controls riêng từ board profile. Package stride khác input raster/DDR stride hoặc Y/UV DMA strides bị từ chối.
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
