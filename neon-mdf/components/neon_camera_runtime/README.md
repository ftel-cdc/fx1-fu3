# Camera runtime — ABI 3, 30/11/2026

Production có một session core, một FreeRTOS camera service và một owner ISP.
Không còn API/service orchestration compatibility hoặc simulation trong firmware.
Tình trạng nghiệm thu và dependencies: [FX1_CAMERA_RUNTIME_PROGRESS.md](../../../guide/FX1_CAMERA_RUNTIME_PROGRESS.md).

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

CSI chọn `NEON_CSI_OUTPUT_STREAM`, unpacked16; không DMA buffers hoặc metadata DDR.
Configure giữ AXIS disabled; arm ISP trước CSI start, sensor stream-on cuối cùng.
Sau sensor stream-on gọi `neon_csi_confirm_link()` với deadline của caller. API này
chờ HS/applied-lanes bằng BUSY, không đợi sensor clock ngay trong configure. Tích hợp
sensor/CSI/ISP boundary và actual capture mapping của board chưa nghiệm thu.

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
Pool có 14 slots × 4096 bytes: tối đa 8 trace records + 4 live outputs + active + pending.
Bound này dành cho scalar ABI hiện có, chưa chứng minh đủ cho full IQ/table payload.

Pending payload bất biến; timeout giữ reference. APPLIED chuyển pin sang active
history; DRAINED giải quyết pending borrow. Frame/trace giữ reference riêng; RETURN
và trace eviction trả đúng reference. `neon_camera_session_profile_copy` copy đầy đủ
payload scalar được giữ cho frame. Serial phân biệt các version dùng cùng profile ID;
association dùng activation thật và watermark retirement modulo, không current ACTIVE_ID.
RAM pool không sở hữu `.bin`, algorithm workspace, hardware bank hoặc resident/table
pins. Hardware vẫn tuân theo UNSEAL/reference protection dù RAM có thể tái sử dụng.

## Statistics và thuật toán

Driver `fx1_isp_stats.c` cung cấp AEC/AWB/AF RAM snapshots: capability check, READY
acquire, leased identity/geometry, indexed LO→HI, wide sums/counts, RELEASE trước
trả về. Không đọc live grid, không ACK event thay release, không chiếm lease có sẵn.

`neon_camera_stats.h` cung cấp pool RAM bốn snapshots. BUILDING chưa được consumer
thấy; publish kiểm tra frame/profile và context riêng từng engine. Pool đầy trả BUSY;
engine thiếu không trở thành complete. Recovery invalidates queued work, giữ storage
của algorithm-held snapshot tới return. Adapter kiểm tra generation/epoch và temporal
update một lần/frame, kể cả modulo wrap.

`neon_camera_3a.h`/`algorithms/fpt_3a_adapter.c` chỉ map structs/units, quản lý workspace
và gọi năm API public của archive `.a` đã bàn giao. Cả sensor/tuning `.bin` phải sống
đến reset; init/format/mode validation thuộc thư viện. Không JSON runtime, không source
thuật toán từ repo khác, không mở rộng header distribution. AWB populations_valid=0;
không bịa UE/OE ROI từ AEC/cell count; giữ nguyên held/Lux/CCT/replay flags từ library.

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
proposal không tự trở thành sensor command hoặc effective control. Chỉ compute worker
truy cập adapter/workspace khi chạy. Serial/generation/recovery/run chống stale work;
STOP cancel queued jobs và giữ active snapshot/claim tới worker trả result. Không free
bins/workspace khi service worker còn sống; reset/reconfigure cần hết mọi job/borrow.

**Full closed loop chưa hoàn tất:** scalar baseline vẫn tắt stats/table consumers;
chưa baseline đầy đủ từ .bin, full IQ/table/resident loading hoặc automatic sensor/AF
actuation. Public IQ ABI `fpt_iq.h` và archive tương ứng đã được copy vào runtime.
IQ profile resolve đã có đường probe RV32. Production còn thiếu profile loader và
đường nối vào owner; AF chưa có bộ bàn giao riêng. Không có thuật toán thay thế,
runtime JSON hoặc fallback về scalar khi yêu cầu full IQ. Các examples hiện chỉ scalar
replay diagnostic. Xem guide/camera-runtime-evidence/FPGA_INTEGRATION.md.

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
