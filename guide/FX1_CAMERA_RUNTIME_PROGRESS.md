# IMX274/native migration — 02/12/2026

Receiver hiện chỉ còn IMX274/native ISP: đã gỡ FPT fallback, selector, headers,
distribution archive, tuning/sensor sketch cũ và FPT-only fixtures/probes.
Bộ native RV32 được build/handoff cùng public headers từ source producer hiện tại;
receiver không có producer build/include/import/copy dependency.

Native artifact audit, native host execution, native RV32 execution trên VP với
synthetic stats và STREAM/DDR cross compile/link đã PASS. Targeted orchestration
fixtures 127 + 2014 + 585 checks, 0 failures. SDK link map chỉ lấy decoder object.
Chưa chạy FPGA/sensor; board_missing vẫn UNSUPPORTED, PHY 1.44/1.5 Gb/s còn cần
xác minh. [Runtime README](../neon-mdf/components/neon_camera_runtime/README.md)
ghi hashes, mapping, ABI, số đo RV32 và các giới hạn bằng chứng.

Các mục bên dưới và camera-runtime-evidence là **lịch sử trước migration**;
commands, package hashes, API hoặc probes cũ trong đó không mô tả build hiện tại.

---

# Camera runtime implementation — 30/11/2026

**Đã thay đổi code, nhưng chưa hoàn thành nghiệm thu toàn bộ M0–M7.**

## Sửa recycle bank và công bố APPLY progress — 01/12/2026

Đã sửa SDK precheck/FSM theo MAS v1.07: sealed-only inactive bank được UNSEAL,
kiểm tra lại active/pending/referenced/CHECK_BUSY trước mutation; chỉ bỏ pin bank
sau readback UNSEAL thành công. Startup giữ pins tới recovery/mode-exit xác nhận.
API vẫn trả PENDING khi nhận yêu cầu; status phân biệt PREPARING → ARMED →
APPLIED với serial/ID/frame, qua owner/service đồng bộ. Hai DDR probes chờ ARMED
trước SOF tiếp theo. Không đổi STREAM thành replay tuần tự; giữ identity thực tế.

**3937 checks / 5 suite host PASS**, backend/service **3067 checks ASan+UBSan**
PASS (LSan không chạy); package audit năm hash và RV32 cross-build PASS.
VP A 5 frame đã PASS profile 7→11, statistics identity, native recycle hai bank
không còn hook UNSEAL, bốn API ARMED, DMA không lỗi/outstanding và STOP drained.
Năm PNG mới tại `image/A_bank_recycle_20261201/`. Vẫn dùng hook resident 1/2
riêng probe để tránh lỗi VP resident-0; allocator production vẫn cho resident 0.
Đây là **SDK recycle acceptance có giới hạn VP**, chưa phải production/FPGA PASS,
không đóng toàn bộ M0–M7. Evidence và inventory/diff riêng lượt sửa:
[Bank recycle / APPLY progress](camera-runtime-evidence/bank-recycle-20261201/README.md).

Phần A replay bên dưới giữ nguyên như lịch sử trước bản sửa precheck này.

## A replay 5 frame với AE/AWB + IQ — 01/12/2026

Đã chạy đủ 5 frame ảnh A bằng archive bàn giao; statistics thật từ VP và UE/OE
offline từ `CC/awb_ue_oe.json` (khớp 256/256 ROI theo MAS). AWB không held,
196 ROI hợp lệ trên cả 5 frame; profile 7→11, resident 1/2 luân phiên, bốn
feedback APPLY, STOP drained PASS. Đủ năm PNG tại `image/A_algorithms_20261201/`
ở workspace root. Không sửa component: hash trước/sau cả 352 file giống nhau.

Đây là nghiệm thu **probe tuần tự**, chưa phải production/FPGA: phải dùng binary
replay riêng đúng geometry/domain sidecar, hook resident 1/2 và owner-only UNSEAL
bank inactive không pending/referenced trước queue. Lượt thử phát hiện precheck
production trả BUSY với bank inactive còn sealed, nên chưa tự recycle được qua
đường này. Hardware xác nhận UNSEAL `TUNE_STATUS 0x7B→0x53` / `0x7A→0x2A`,
sau đó loader/SEAL/APPLY và frame identity đúng. Không sửa precheck trong lượt
test theo yêu cầu giữ nguyên component. AF/CNF/sensor-effective/FPGA timing vẫn
chưa nghiệm thu; không xem RAW replay là exposure/gain đã có hiệu lực.
Chi tiết, giới hạn, các lượt fail và bằng chứng:
[A algorithms replay](camera-runtime-evidence/A-algorithms-20261201/README.md).

## Thử resident 1 cho frame đầu, không sửa component

Probe có lựa chọn build test-only `FX1_IQ_PROBE_FIRST_RESIDENT=1`. Đã chạy một frame
RGGB RAW10 2592×1944 qua DDR CROP, giữ IQ authored: resident 1 nạp/validate thành
công, frame 1/profile 7 và STOP PASS. LSC status 0xD2 chứng minh resident 1 valid/active.
DMA đủ 10.077.696 byte đọc và 7.558.272 byte ghi, không lỗi.

Đối chứng cùng hook với resident 0 xác định lỗi xuất hiện chính xác sau ghi
LSC_LOAD_CTRL=0x100 (offset 0x410), LSC_ERROR 0→1; TUNE_MODE=1, profile status=0x80.
Giữ nguyên component (đã đối chiếu diff và hash file mới trước/sau). Chỉ probe,
CMake option và tài liệu/evidence thay đổi. Allocator production vẫn mặc định chọn 0;
không tự đưa hook này thành fallback hoặc tuyên bố stream/3A/FPGA đã qua.
Chi tiết: [đối chứng resident](camera-runtime-evidence/resident-20261130/README.md).

## Nối feedback 3A/IQ vào runtime — lượt triển khai hiện tại

Kế hoạch hiện tại: [FX1_CAMERA_RUNTIME_PLAN.md](FX1_CAMERA_RUNTIME_PLAN.md).
Working tree sạch khi bắt đầu; không tìm thấy AGENTS.md áp dụng hoặc file plan gốc
ở workspace. Không sửa producer, distribution headers, archive hoặc hai binary.

| Mốc | Đã triển khai | Giới hạn nghiệm thu |
|---|---|---|
| M0 | Audit 5 handoff hashes, exported 3A/IQ APIs; MAS §6.4.7, LSC/EE, §9.6–9.9; inventory caller | Package 2592×1944 RAW10 RGGB. AF API chưa có; CNF ABI thiếu GF_EPS; sensor port chưa bàn giao |
| M1 | Native profile ABI 2 thay scalar format; session ABI 4; 2 staging slots × 24576 bytes; history/output metadata không pin payload | Có một IQ output scratch 21784 bytes riêng cho worker, không giả là không tốn RAM |
| M2 | Native profile bật/configure statistics. Owner tiếp tục leased read → snapshot → release → identity matching | AWB ROI scalar UE/OE chưa có trong readout; không dùng JSON/AEC/qualified counts bù vào |
| M3 | `fpt_iq_adapter.c`, startup strict init, AE/AWB → IQ với measured gain và Lux/CCT validity từ library | AWB giữ held theo ABI; không có AF algorithm/actuator. Không bỏ qua mode mismatch |
| M4 | Scalar/table loader bounded 64 entries/turn, readback/confirmation, resident pins, SEAL/APPLY. Owner tự tiêu thụ kết quả, không dừng ở proposal queue | VP native enabled test bị chặn LSC resident 0; chưa có hardware acceptance |
| M5 | Sensor submit/observe/capture port, proposed/accepted/effective records; WB/DG journal theo profile serial; startup controls từ `.a` | Sensor files cũ là review-only sketches, không được chọn. Chưa có vendor mode/register/capture-effective contract đã xác minh |
| M6 | IQ scratch borrow qua serial; retry giữ staged payload; stale/timeout/STOP không ghi đè output đang dùng. DROP/quarantine giữ quy tắc runtime | Host tests không chứng minh WCET/cache/IRQ/backpressure trên FPGA. Accepted sensor records chưa observed vẫn giữ |
| M7 | Example `FX1_CAMERA_STREAM` dùng cùng service, PAD phần cứng, STREAM không input DDR ring; cross-build | Default `board_missing.c` trả UNSUPPORTED, không giả chạy board. Chưa có thiết bị UART/board port cho nghiệm thu FPGA |

Luồng code mới: statistics snapshot + capture proof → worker AE/AWB `.a` → IQ `.a`
→ owner sensor submit và native profile staging → table checks → SEAL/APPLY →
output identity/applied frame. Metadata IQ ghi source frame/profile/sequence,
measured exposure/gain, Lux/CCT và library flags; startup không gắn nhãn measured.
IQ output không đổi được giữ active, không tạo reload/APPLY/drain không cần thiết.
Sensor observation cấp validity riêng; không coi I2C OK
là effective. Board capture nhận identity/context và WB đã gắn đúng profile serial;
provider bổ sung source sequence/exposure/analog gain có bằng chứng.

Chỉ một consumer tự động trong service. Khi bật feedback, manual APPLY,
CAPTURE_EVIDENCE và COLLECT_PROPOSAL bị từ chối. Không có runtime hoặc owner thứ hai.
API copy toàn bộ profile từ frame history đã xóa; caller/test chuyển sang metadata
history. Giữ block helpers hiện có; không dùng helper legacy để nạp profile mode.

Kiểm chứng hiện có:

- 5 host suites chọn theo phần thay đổi: session 547, profiles 220, pipeline 103,
  backend 431, service 2461 checks; tổng 3762 checks, 0 failures. Bao gồm full
  table transport/readback negative case và automatic IQ feedback/APPLY BUSY retry,
  acceptance chưa phải effective, STOP với profile chưa có SOF áp dụng.
- Cross-build DDR example, RV32 package probe, native IQ loader probe và stream app.
  Chỉ còn warning linker RWX segment từ linker layout hiện có.
- RV32 trên VP: adapter startup WB, measured-gain resolve, native validation và
  wrong-mode refusal PASS. Đây là archive/adapter evidence, không là ảnh/FPGA.
- DDR DMA diagnostic 8 frame PASS, giữ default IQ/statistics disabled. Không dùng
  kết quả này để kết luận feedback đầy đủ hoặc timing bên trong các block.
- Native enabled VP test: LSC LOAD_BEGIN resident 0 thất bại trước frame đầu.
  TUNE_MODE=1, TUNE_STATUS=0, LSC_PROFILE_STATUS=0x80 (geometry valid, không resident
  valid/active), LOAD_STATUS=0, LSC_ERROR=1 ACTIVE_LOAD_REJECT, TUNE_ERROR=0.
  Đối chiếu MAS §6.9.4.1 trang 79–80: sau reset không có active resident, load đầu
  vào resident 0 phải được nhận. Đã giữ failure, không đổi caps/read-only hoặc né
  bằng scalar fallback. Cần đối chiếu VP/RTL thực trước khi nghiệm thu loader.

Không đánh dấu M4/M5/M7 hoàn tất. Các phần còn bị chặn được liệt kê trong README
của example stream; chưa flash board, chưa commit/push.

Bằng chứng lưu trong repository: [host checks](camera-runtime-evidence/feedback-20261130/host-tests.txt),
[RV32 package probe](camera-runtime-evidence/feedback-20261130/package-probe.log),
[DMA report](camera-runtime-evidence/feedback-20261130/dma-report.md),
[LSC failure](camera-runtime-evidence/feedback-20261130/iq-loader-blocked.log),
[board port chưa bàn giao](camera-runtime-evidence/feedback-20261130/stream-no-port.log),
[artifact hashes](camera-runtime-evidence/feedback-20261130/artifacts.txt).
Lượt LSC cuối đã tắt live consumers trong pha idle trước INIT và chỉ bật sau load;
VP vẫn trả cùng rejection. Chưa có full IQ image/timing acceptance.

Các mục bên dưới là lịch sử trước đợt nối feedback này.
Chuẩn thực thi là `FX1_CAMERA_RUNTIME_PLAN.md` và MAS v1.07 SHA-256
`c66dd1c52825e3655fc4b58f7012c51cf82ffeb5d335576fec8138e5adef9f1b`.
File guide cũ là mô tả baseline/lịch sử. Không có AGENTS.md áp dụng trong workspace/repo.
Không commit/push; baseline git của `fx1-fu3` sạch trước khi sửa.

## VP DDR DMA CROP kiểm tra nhiều frame

Đã chạy VP với INPUT_PAD tắt bằng policy CROP, nguồn DDR DMA và cùng camera
service. Bài nhỏ 16 frame và bài BGGR 2688×1520 / 8 frame đều PASS.
Output active ảnh đầy đủ là 2686×1518. Bốn output slots cuối có payload giống
nhau khi replay cùng RAW. DMA totals đúng số frame, không AXI errors.

Trace RAM được in sau STOP. Batch bốn frame đầu đi sát nhau, frame 5–8 có
refill gaps khoảng 38–41% duration của frame. Chưa nghiệm thu zero-gap hoặc
nhiều frame chồng lấp ở từng block. Scalar diagnostic bật WB/DG, demosaic,
CSC và OFMT; IQ tables/statistics vẫn tắt. Chi tiết commands, timestamps và
giới hạn trong FX1_NEON_ISP_RUN.md. Log/ảnh tại /tmp/fx1-vp-crop/optimized.

Đã tăng stack task replay sau stack-overflow ở lượt đầu. Build RelWithDebInfo
cuối PASS, còn cấu hình O0 từng hết VP timeout dù DMA đủ 8 frame và chưa
được nghiệm thu. Chạy riêng backend host regression, 404 checks PASS.

## Bàn giao public IQ ABI

`isp_19_11` có `include/fpt_iq.h` và `core/fpt_iq.c` trong target
`isp_3a_distribution`. Wrapper giải mã cặp binary bằng decoder hiện có, gọi
các hàm IQ trong thư viện và trả tham số, LUT, mesh đã resolve cho 16 block
pipeline của package hiện tại. Output do caller sở hữu và có thể giữ độc lập
với context/binary đầu vào. ABI v1 kiểm chế độ sensor và dùng full active raster
của package typed. Các cấu hình khác cần được đánh giá riêng.

Archive RV32 và public header mới đã được copy vào `algorithms/isp_3a/`.
CMake của firmware tiếp tục dùng archive nội bộ. Tám archive members của bản
trước vẫn giống từng byte. Hai `.bin` build lại khớp bản đã bàn giao.
Nguồn nội suy đang rỗng nên bản build này lấy object nội suy từ archive đã
phát hành bằng `ISP_IQ_INTERPOLATION_RELEASE` ở phía producer.

Cross-build `fx1_isp_image` và `fx1_3a_package_probe` đã qua. Một lượt probe
RV32 trên VP kiểm tra 3A cùng IQ baseline, trigger và reset, kết quả PASS.
`fpt_iq_profile_t` chiếm 21.784 byte trên RV32, lớn hơn slot scalar hiện tại.

ISP runtime vẫn cần loader register/table, dung lượng pool phù hợp và đường
áp profile từ service. Chưa có nghiệm thu IQ trên FPGA. Các nhận định về
thiếu public IQ header ở phần lịch sử bên dưới thuộc bản trước handoff này.

## Đợt nối FPGA direct stream và compute — 30/11/2026

**Đã sửa implementation; I0–I8/M0–M7 vẫn chưa được nghiệm thu đầy đủ.**
Thay đổi đợt này không xóa hoặc di chuyển file; các deletion/move manifests bên dưới
thuộc đợt triển khai trước. Working tree có sẵn thay đổi từ đợt trước và được giữ lại.

Đã thực hiện:

- Session ABI **3**: source DDR/STREAM và PAD/CROP tường minh, geometry external/active
  theo MAS; direct stream không có RAW spans/stride hoặc SUBMIT. Probe INPUT_STREAM
  khi chọn stream; INPUT_PAD theo policy và phase. FPGA được xác định đã có INPUT_PAD
  và handoff 16-bit/mẫu; không thêm software padding, width converter hoặc fallback.
- Backend ghi SEL=1, giữ IDMA_EN=1, arm output sau kiểm geometry readback. Direct output
  dùng NO_INPUT_SLOT, request_serial=0; stream tag/admission clock giữ riêng với capture
  time. Batch/recycle vẫn cùng backend/owner; không có input allocation/VALID giả.
- CSI direct mode không đòi DMA buffers/metadata DDR, không enable/start RAW DMA;
  AXIS chỉ enable ở start. Configure không chờ ACTIVE_LANES_APPLIED trước clock HS;
  `neon_csi_confirm_link()` xác nhận không blocking sau sensor stream-on đúng MAS 9.1.
  Cắt CSI giữa frame vẫn đòi coordinated ISP recovery; driver không tự tuyên bố drain.
- Owner-only `read_stats` gọi leased decoders rồi release trước khi trả RAM. Engines
  chọn capture không còn bị blanket discard; engine khác/STOP vẫn drain có kiểm soát.
- `camera_jobs.c` nối keyed assembly → snapshot pool 4 → hai job/result reservations →
  adapter AE/AWB gọi public `.a` → proposal queue 2. Tám capture-evidence records có
  expiry; thiếu/khác context, effective controls hoặc capture proof thì không chạy
  thuật toán. Queue đầy không overwrite, job quá hạn/cũ không được publish kết quả.
- Compute worker của cùng service không MMIO/I2C, dùng workspace tuần tự. Recovery/run
  identity buộc reset/reinit trước dùng context mới. STOP lấy lại queued jobs, giữ HELD
  snapshot và claim tới result của active job; timeout không giải phóng bộ nhớ đang dùng.
- Deadline direct-stream contexts dùng ISP admission frontier và output identities,
  không tạo RAW requests hay dùng frontier làm sensor-frame mapping. Admission mới
  không gia hạn context cũ. Stream repair giữ cumulative evidence, W1C đúng cause đã
  copy và quarantine compute; DROP riêng không tự coi là capture corruption.
- Public commands nhận capture evidence/collect proposals và status transport/compute;
  đây chưa phải sensor driver, AF hoặc full IQ feedback. `.bin`, `.a`, public fpt header
  giữ nguyên bytes; không import source thuật toán hoặc JSON runtime.

Bằng chứng mới:

- **4014 checks / 11 host suites, 0 failures**: pipeline 103, CSI direct 41,
  historical host model 597, MAS contract 82, session 551, backend/IRQ 404,
  FreeRTOS 1813, stats 67, adapter 72, profiles 244, controls 40.
- ASan+UBSan cùng suite; register contract vẫn native theo recipe. LSan không chạy
  (`detect_leaks=0`). Log cuối cùng ở `fpga-host-tests.log`, `fpga-host-asan.log`.
- Cross-build ba camera entry points, IRQ/package probes và CSI/PHY driver riêng với
  CONFIG_NEON_MDF_DRIVER_CSI=y. Các examples vẫn là **scalar replay diagnostic**;
  build pass không biến chúng thành full binary-driven FPGA camera.
- Probe archive RV32 thật chạy synthetic pipeline jobs PASS, flags **0x3B** vẫn giữ
  AWB_HELD/REPLAY/Lux/CCT flags, pipeline RAM **533416 bytes** (không gồm workspace
  `.a` 82424 bytes, queues/service/profile pool). Đây là ABI/ownership evidence, không
  là ISP statistics thật hoặc sensor feedback. Xem `fpga-package-probe.log`.
- Audit lại exact hashes, exported symbols và 8/8 archive members byte-identical với
  recorded source-build objects: `fpga-artifact-audit.txt`. Candidate headers chỉ được
  dùng trong diagnostic probe, chưa nhập production SDK.
- Candidate decoder/IQ probe qua archive thật: guarded structs không hỏng canary;
  decode, frame/BLC/LSC/coefficient/BPC/Gamma/noise/EE/CNF calls trả ISP_OK. Inventory
  16 blocks và giới hạn ABI qualification ở `FPGA_INTEGRATION.md` và
  `iq-candidate-probe.{c,cmake,log}`. Không có ISP writes trong probe này.
- Không thấy serial devices `/dev/ttyUSB*`, `/dev/ttyACM*`, `/dev/serial/by-id/*`;
  openocd/xsct/vivado/JLinkExe không có trong PATH. **Chưa chạy FPGA/board**; không có
  pixel golden, cache/coherency, timing/WCET, lỗi MIPI hoặc sensor effectiveness proof.

Phần chưa hoàn thành và dependency:

1. **I0 partial:** object equality và guarded calls là local compatibility observations;
   chưa có release/header-hash manifest cho IQ/AF. CMake source có install public headers,
   nhưng tài liệu distribution receiver chỉ cam kết fpt_3a.h. Cần đóng gói/xác nhận nguyên
   header closure đúng archive, ISA/ABI/schema và lifetime. Không kết luận thiếu code IQ.
2. **I1/I2/I4/I8 partial:** direct source/pump/jobs đã có host và cross evidence, chưa có
   live input, coherent hardware payload, pixel reference, bank-copy WCET hoặc long-run
   kernel/board proof. Mỗi pump copy tối đa một result bank; full-grid MMIO cost cần đo,
   nếu vượt recycle budget phải chia nhỏ decoder. Không nhận host pass làm timing proof.
3. **I3/I6 chưa nối production:** baseline vẫn scalar diagnostic, stats và table consumers
   tắt; chưa package-derived stats configuration/full typed IQ payload, table/resident
   loader/pins hoặc dynamic SEAL/APPLY. Enabled blocks không được coi là applied từ
   candidate probe. Không có scalar fallback khi yêu cầu full IQ; payload ABI khác scalar
   vẫn bị từ chối trước mutation. Bound 14×4096 chỉ áp dụng scalar, không full IQ.
4. **I5:** cần sensor control/mode/group hold/limits và effective-frame proof, durable
   CSI→admission/ingress mapping và capture-error attribution của FPGA thật. Phần mềm
   không tự suy từ aggregate CSI counters, I2C success hoặc độ trễ hard-code.
5. **I7:** candidate AF API nhận metric 32-bit trong khi MAS cung cấp windows 64-bit;
   cần library metric-conversion contract và actuator/settling data. Chưa AF adapter/search
   hoặc lens actuation; không tự normalize/narrow để giả hỗ trợ AF.
6. Tích hợp start/stop sensor+CSI theo boundary và BSP/cache/IRQ/CDC thực; common recovery
   reload full binary-derived baseline/tables; migrate examples sang full pipeline sau khi
   các dependency trên được đáp ứng. Hiện chưa có board source integration để nghiệm thu.


**Các mục bên dưới giữ bằng chứng đợt trước (ABI 2 / 3489 checks). Trạng thái hiện tại là đợt ABI 3 ở trên; không dùng các câu “chưa nối pump” lịch sử làm hiện trạng mới.**

## Lịch sử kế hoạch nối tiếp trước đợt direct-stream implementation — đính chính kết luận capability/package

Topology đã xác định tiếp: **FPGA MIPI CSI-2 → AXI4-Stream → ISP**, không qua
DDR RAW/IDMA read ở đường chính. Mục 14.14 của plan ghi bus/sideband bridge,
source-specific API và metadata/geometry/STOP contracts. Code hiện vẫn hard-code
DDR source; chưa triển khai hoặc nghiệm thu direct stream. SEL=1 vẫn cần IDMA_EN=1
để enable input path, không dùng RAW VALID/submission cho từng sensor frame.

Hướng nghiệm thu mới: **board trực tiếp, không yêu cầu VP PASS trước**. Mục 14.13
của plan ghi đường AEC theo MAS và thứ tự board bring-up. Chưa có board run mới;
log VP và 3489 host checks bên dưới là evidence đã có, không phải acceptance board.

Đã cập nhật **mục 14 (I0–I8)** của
[FX1_CAMERA_RUNTIME_PLAN.md](../../FX1_CAMERA_RUNTIME_PLAN.md). Đây là kế hoạch,
không phải code/pipeline mới đã triển khai; số checks và log bên dưới giữ nguyên.

- `INPUT_PAD` chỉ cần cho padding được yêu cầu, không là điều kiện để mọi BGGR
  chạy. MAS cho phép CROP=1. Backend hiện bắt buộc bit này quá rộng; I1 sửa explicit
  crop/pad và derived active geometry trong cùng runtime, rồi chạy VP reference.
  Log UNSUPPORTED cũ chứng minh **SDK check đã chặn**, chưa chứng minh VP không xuất
  được ảnh BGGR crop. Chưa chạy lại image bằng crop-mode code vì code đó chưa sửa.
- Archive SDK hash trùng bản distribution của repo nguồn. `isp_19_11/include/isp/`
  có candidate IQ/AF/decoder headers với symbol đã export; receiver distribution doc
  hiện chỉ cam kết `fpt_3a.h`. I0 xác minh release/header closure và đóng gói đúng
  supported headers trước khi dùng, không mặc định thiếu code hoặc cần archive mới.
- Thứ tự: I0 qualification; I1 geometry/VP và I2 stats transport làm phần độc lập;
  I3 package baseline/statistics/full IQ; I4 automatic AE/AWB jobs; I5 effective
  sensor/lens context; I6 dynamic IQ/profile; I7 AF có metric/actuator contract;
  I8 worker/STOP/recovery và toàn tuyến. Không compile source thuật toán vào SDK.

## Audit và quyết định đã triển khai

[Artifact audit](camera-runtime-evidence/ARTIFACT_AUDIT.md) ghi exact hashes, archive
members, public API, format/ISA observations và dependency matrix.
[Exported symbols](camera-runtime-evidence/archive-symbols.txt) không thay thế public ABI.

Chỉ có một distribution `libisp_3a.a` và `fpt_3a.h`; có AE/AWB process, không có public
AF hoặc IQ resolver/profile/table API trong receiver header đã nhập vào SDK.
Candidate headers nguồn phải qualified theo I0; không tự đoán ABI từ symbols hoặc
compile thuật toán từ `isp_19_11` hoặc viết thuật toán thay thế. Hai `.bin` được chuyển nguyên bytes; runtime gọi init
của thư viện để validate, không parse JSON hay tự dựng decoder/schema.

Probe thực xác nhận binary sensor **2592×1944 RAW10 RGGB**, AEC/AWB grid **16×16**,
AWB UE/OE RAW12 **96/3744**. Workspace **82424 bytes**, alignment **8**.
Synthetic process của archive trả flags **0x3B**: REPLAY, AWB_HELD, LUX_VALID,
CCT_VALID, CCT_INITIAL; không bật UNSCREENED_AWB. Đây không phải camera measurement.

Contract mới: backend ABI 2; input/output rings 4/4, request/result records 8,
profile history trace 8, RAM profile slots 14 × 4096 bytes. Bốn context credits do
hardware quản lý, không được suy từ IRQ hoặc tổng số ảnh sống trong RAM.
Input reuse bảo thủ sau successful retirement hoặc authoritative drain; không dùng
IDMA counter/coalesced IRQ hoặc VALID clear đơn độc để trả RAW.

## Tiến độ M0–M7

| Mốc | Code/bằng chứng đã có | Phần chưa nghiệm thu / dependency |
|---|---|---|
| M0 | Audit artifacts/API/callers; MAS DMA, statistics, ownership/profile/recovery; CSR/regmap/YAML CHECK 626 registers / 886 fields; ABI/state/pool và input-reuse policy | Chưa có publisher compatibility manifest/AF/IQ handoff; chưa audit RTL phù hợp MAS mới; VP capability mismatch ghi bên dưới |
| M1 | Input/output allocation và rotation riêng; software serial độc lập tag; batch VALID, batch DONE observation và batch DONE→cache→FREE; một START/STOP, nhiều frame in-flight; terminal results hữu hạn; example arm bốn trước chờ output | Chưa có target streaming image/admission trace; input giữ tới retirement, chưa early release; chưa source CSI/live hoặc source queue sâu hơn hardware ring |
| M2 | STOP mailbox; owner fairness; deadlines riêng request/profile/STOP; lost-wakeup recheck; stable recovery/abort records; STOP recovery khi head bị giữ; preserved DONE; claim và payload giữ qua timeout; synchronous detach | Host + VP IRQ probe PASS; common-recovery reload/restart và long-run kernel/cache/board stress chưa nghiệm thu |
| M3 | AEC/AWB/AF leased RAM decoders, capability/geometry/identity checks, LO→HI wide reads, release; bounded snapshot pool, per-engine context matching, incomplete/held/recovery behavior | **Chưa nối snapshot pump vào service**; scalar profile hiện tắt stats nên backend vẫn discard. Full coherent owner pipeline cần supported profile/statistics/tuning contract và effective mapping; chưa có hardware statistics payload comparison |
| M4 | Adapter map dữ liệu và gọi `.a`; giữ binary/workspace lifetime; không duplicate/stale update; AWB populations_valid=0; flags giữ nguyên. Control history phân biệt proposed/accepted/rejected/observed effective; source sequence khác ingress ID | Package probe thật PASS; AE/AWB chỉ explicit adapter calls, chưa automatic worker feedback. AF public ABI thiếu; sensor/lens drivers và xác nhận effective frame/settling thiếu; không gọi là closed-loop |
| M5 | Fixed RAM profile pool và references cho pending/active/live/trace; copy immutable scalar payload; history đúng activation/frame ngay khi reuse profile ID; pool reuse không đồng nghĩa hardware unlock | **Chưa có full IQ resolver/table integration** vì thiếu public IQ ABI, schema/output/table contract và compatible package. Bound 4096 bytes chỉ qualified cho scalar payload hiện tại; không coi là full-IQ capacity |
| M6 | Xóa production legacy orchestration/API/service; archive/binaries sang runtime, sensor sketches sang driver; hai example cũ dùng cùng source camera service; retained historical model chỉ ở host tests | Camera production source/build không còn old include/owner/target. Không biến host model thành runtime hoặc bằng chứng MAS. Sensor sketches chưa link/chọn; tài liệu lịch sử có thể còn tên cũ |
| M7 | 9 host suites, sanitizer, package audit, cross-build 3 camera entry points và 2 probes; VP mới thực chạy package/IRQ probes | VP image UNSUPPORTED trước DMA; chưa pixel golden, admission/retirement multi-frame trace, DDR/WCET/profile gap/cache/board evidence. Không có 4K30 claim |

Không đánh dấu M1–M5/M7 complete chỉ vì host pass. Các module statistics/controls/3A
đã có implementation/test, nhưng chưa là automatic stats→3A→IQ→SEAL/APPLY pipeline.
Dependency thiếu không được lấp bằng AF/IQ giả, sửa distribution header hoặc runtime thứ hai.

## Host evidence

Entry point:

```sh
make -C fx1-fu3/neon-mdf/tests/camera_hal test BUILD=/tmp/fx1-camera-runtime-1130
```

**3489 checks, 0 failures**:

| Suite | Checks |
|---|---:|
| Historical host model, giữ property coverage | 597 |
| MAS register/block contract | 82 |
| Session / requests / profile history | 551 |
| FX1 backend / IRQ / batch / recovery | 259 |
| FreeRTOS owner / tickets / deadlines | 1577 |
| Statistics / snapshot pool | 67 |
| Adapter ABI mapping với fake library riêng host | 72 |
| RAM profile pool / references | 244 |
| Proposed / accepted / effective controls | 40 |

Package audit kiểm bốn exact handoff hashes, chỉ một archive, không production legacy
owner/include, algorithm-source import hoặc runtime JSON dependency. Fake library test
không thay distribution RV32 trong firmware.

ASan+UBSan PASS cùng host suite (8 executable instrumented; register/block contract
recipe vẫn native). `detect_leaks=0` do giới hạn sandbox đã biết; không tuyên bố LSan PASS.
Bounded tests gồm: arm bốn trước DONE đầu, input batch một W1S; completion batch;
out-of-order RETURN không skip held head; batch recycle một W1C; capture timestamp
validity/timebase/wrap; request result queue saturation; timeout không drain; bốn abort
contexts; scalar payload immutable qua timeout; profile ID reuse/history eviction; wide
RAW12 sum 33,965,568,000; per-engine tags; slow/held snapshot qua recovery; binary strict,
replay, wrong-mode/version/truncated/corrupt rejection; stream liên tục 48 ticks với mỗi request
12 ticks dưới timeout 20 (không dùng deadline phiên).

## Cross-build và VP mới

RV32IMAFC / ilp32f, xPack GCC **15.2.0**. Build outputs nằm trong `/tmp`:

- `/tmp/fx1-camera-runtime-cross`: 64×48, 8 frames; camera image, IRQ probe, real-package probe.
- `/tmp/fx1-camera-runtime-bayer`: migrated `ISP_Bayer_AE`, default geometry.
- `/tmp/fx1-camera-runtime-freertos`: migrated `FX1_ISP_Image_FreeRTOS`, default geometry.

Link warning hiện có: ELF LOAD segment RWX; không che hoặc sửa linker ngoài scope.
Probe thật phát hiện rồi sửa link order: archive phải đứng trước BSP/libgcc để resolve
`__udivdi3`. Không dùng host/fake archive để làm cross-build pass.

VP vừa pull ở `fx1/vp/bin/VP_FX1_V3.0/fx1_soc`:

- SDK repo `fx1`: `5a1db5235732a92e2691bd89195fbfb74b4c8df6`.
- CDC-VP binary revision: `2137d7a616f528682b669a27cddd4fdf2f7290fd`, clean at configure.
- Binary SHA-256: `baa5c9e973bbf7a7b47dd00c052093bb824bc0b682faf2eb7150e2eff2db5579`.
- Package probe **PASS**: real archive init + synthetic process/duplicate refusal + binary faults.
- IRQ/PLIC lifecycle probe **PASS**.
- Camera image: version `0x00010007`, TUNE_ID `0x54554E45`,
  **TUNE_CAPS `0x003FFFFF` thiếu INPUT_PAD bit 22 (`0x00400000`)**.
  START trả UNSUPPORTED, firmware fail `0xCA01`; traffic report IDMA/ODMA **0 transactions**.
  Lần chạy này bị yêu cầu INPUT_PAD vô điều kiện của backend chặn. Điều này không
  chứng minh VP lỗi BGGR/crop. I1 sẽ chọn CROP hợp lệ bằng cấu hình explicit và derive
  geometry đúng; không fake capability hoặc âm thầm đổi mode được yêu cầu.

Reproduce (từ workspace):

```sh
fx1/vp/bin/VP_FX1_V3.0/fx1_soc --fw /tmp/fx1-camera-runtime-cross/fx1_3a_package_probe.elf --timeout-ms 6000
fx1/vp/bin/VP_FX1_V3.0/fx1_soc --fw /tmp/fx1-camera-runtime-cross/fx1_camera_irq_port_probe.elf --timeout-ms 100
fx1/vp/bin/VP_FX1_V3.0/fx1_soc --fw /tmp/fx1-camera-runtime-cross/fx1_isp_image.elf --timeout-ms 200 --traffic-report /tmp/fx1-camera-new-vp-traffic.json
```

VP không có cache và không timing-accurate cho CPU-versus-DMA; mọi con số simulated
trong log chỉ là lần chạy này. Chưa có board được cấu hình để chứng minh cache/coherency,
ảnh, sensor control latency, settling, DDR/IRQ/recycle/algorithm WCET hoặc performance.

## Dependency và bước còn lại

1. Qualified AF header/API đã export nếu thuộc supported release; xác minh bridge
   MAS metrics 64-bit → API metric 32-bit và actuator/settling contract. Chỉ yêu cầu
   phát hành bổ sung khi thiếu conversion/API hoặc dữ liệu phần cứng thật.
2. Qualified/đóng gói IQ/decoder header closure tương ứng archive hiện có; đối chiếu
   full scalar/table/resident outputs và tuning với MAS. Dùng API đã export khi đủ
   contract; chỉ yêu cầu package mới cho gaps xác minh được, không chỉ vì chưa import headers.
3. Sensor mode/control driver đã review, frame-source mapping/effective evidence và VCM settling.
   Sensor sketches cũ có calls I2C nhưng register/latency là review-only, chưa
   qualified hoặc link vào production. Replay không feedback sensor.
4. Sửa geometry/capability gating theo I1, probe actual board rồi nghiệm thu image,
   AEC readout, multi-frame/fault/STOP và pixel golden trực tiếp trên board. INPUT_PAD
   chỉ cần cho config thật sự dùng PAD; VP không là prerequisite. Đo cache/timing thật.
5. Nối các module snapshot/adapter/control/profile vào owner sau khi có supported profile và
   calibration contracts; hoàn thiện CSI source, full tables, common recovery reload và M7 acceptance.

## File deletion / move inventory

[Callers trước khi xóa](camera-runtime-evidence/callers-before.txt),
[deletion manifest](camera-runtime-evidence/deleted-files.txt),
[move manifest](camera-runtime-evidence/moved-files.txt).

Bỏ camera legacy/ref thuật toán, duplicate init, FTEL auto/frame/stream/init orchestration,
service FTEL, public HAL/simulation production và caller/test hooks cũ. Giữ CSR/register,
block/table helpers, BSP/PLIC/cache hooks. Suite 597 checks được chuyển cùng model sang
host-only fixture và đổi symbol; test runtime cũ 977 dòng đã bị loại khỏi baseline TESTS
vì PHY interface thay trước đó được thay bằng session/service suites đang chạy. Không bỏ
active baseline checks để làm pass.
