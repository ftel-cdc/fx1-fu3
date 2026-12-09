# Thay đổi nối 3A/IQ vào camera runtime

Không xóa hoặc di chuyển file nguồn. Bỏ scalar profile ABI cũ và API
`neon_camera_session_profile_copy`; caller/test chuyển native profile và metadata history.
Không sửa distribution `.a`, public fpt headers, hai `.bin`, producer hoặc register map.

Các nhóm mới:

```text
examples/FX1_CAMERA_STREAM/             app stream + contract board, default BLOCKED
neon-mdf/components/neon_camera_runtime/
  algorithms/fpt_iq_adapter.c           ABI conversion/call .a
  include/neon_camera_feedback.h        board transport + owner feedback state
  src/camera_feedback.c                 capture proof, sensor tracking, IQ staging
neon-mdf/components/driver/isp/platform/fx1/
  fx1_isp_profile.h                     native payload + statistics configuration
  fx1_isp_iq_loader.h/.c                validation, capabilities, scalar loading
  fx1_isp_iq_tables.c                   bounded table/resident loading/confirmation
```

Runtime/service hiện có được sửa để init/compute IQ, quản lý borrow và tự APPLY;
không tạo runtime/ISP owner thứ hai. Pool staging còn 2×24576 bytes; một IQ output
scratch riêng 21784 bytes. Output/history không giữ full payload. Journal 14 records
nhỏ chứa metadata controls/context và nguồn IQ, không phải 14 payload.

Example FPGA cần board port đã xác minh. Native enabled VP loader bị chặn LSC
LOAD_BEGIN resident 0; chi tiết trạng thái và giới hạn trong progress.

Danh sách file của lượt thay đổi (M = sửa, ?? = tạo):

```text
 M examples/FX1_ISP_Image/CMakeLists.txt
 M examples/FX1_ISP_Image/Src/main.c
 M guide/FX1_CAMERA_RUNTIME_PROGRESS.md
 M neon-mdf/components/driver/isp/CMakeLists.txt
 M neon-mdf/components/driver/isp/neon_isp_session.h
 M neon-mdf/components/driver/isp/platform/fx1/fx1_isp_backend.c
 M neon-mdf/components/driver/isp/platform/fx1/fx1_isp_backend.h
 M neon-mdf/components/driver/isp/platform/fx1/fx1_isp_profile_txn.c
 M neon-mdf/components/driver/isp/platform/fx1/fx1_isp_profile_txn.h
 M neon-mdf/components/neon_camera_runtime/CMakeLists.txt
 M neon-mdf/components/neon_camera_runtime/README.md
 M neon-mdf/components/neon_camera_runtime/include/neon_camera_controls.h
 M neon-mdf/components/neon_camera_runtime/include/neon_camera_frame.h
 M neon-mdf/components/neon_camera_runtime/include/neon_camera_iq.h
 M neon-mdf/components/neon_camera_runtime/include/neon_camera_jobs.h
 M neon-mdf/components/neon_camera_runtime/include/neon_camera_profiles.h
 M neon-mdf/components/neon_camera_runtime/include/neon_camera_runtime.h
 M neon-mdf/components/neon_camera_runtime/include/neon_camera_status.h
 M neon-mdf/components/neon_camera_runtime/src/camera_buffers.c
 M neon-mdf/components/neon_camera_runtime/src/camera_events.c
 M neon-mdf/components/neon_camera_runtime/src/camera_history.c
 M neon-mdf/components/neon_camera_runtime/src/camera_jobs.c
 M neon-mdf/components/neon_camera_runtime/src/camera_profiles.c
 M neon-mdf/components/neon_camera_runtime/src/camera_scheduler.c
 M neon-mdf/rtos/services/camera/include/neon_camera_freertos.h
 M neon-mdf/rtos/services/camera/neon_camera_compute_freertos.c
 M neon-mdf/rtos/services/camera/neon_camera_freertos.c
 M neon-mdf/tests/camera_hal/Makefile
 M neon-mdf/tests/camera_hal/fx1_3a_package_probe.c
 M neon-mdf/tests/camera_hal/host/fpt_library.c
 M neon-mdf/tests/camera_hal/host/isp_runtime_mmio.h
 M neon-mdf/tests/camera_hal/test_camera_freertos.c
 M neon-mdf/tests/camera_hal/test_camera_session.c
 M neon-mdf/tests/camera_hal/test_fx1_camera_irq.c
?? examples/FX1_CAMERA_STREAM/CMakeLists.txt
?? examples/FX1_CAMERA_STREAM/Inc/FreeRTOSConfig.h
?? examples/FX1_CAMERA_STREAM/Inc/fx1_camera_stream_board.h
?? examples/FX1_CAMERA_STREAM/README.md
?? examples/FX1_CAMERA_STREAM/Src/board_missing.c
?? examples/FX1_CAMERA_STREAM/Src/main.c
?? examples/FX1_CAMERA_STREAM/sdkconfig
?? guide/FX1_CAMERA_FEEDBACK_CHANGES.md
?? guide/FX1_CAMERA_RUNTIME_PLAN.md
?? guide/camera-runtime-evidence/feedback-20261130/artifacts.txt
?? guide/camera-runtime-evidence/feedback-20261130/dma-report.md
?? guide/camera-runtime-evidence/feedback-20261130/host-tests.txt
?? neon-mdf/components/driver/isp/platform/fx1/fx1_isp_iq_loader.c
?? neon-mdf/components/driver/isp/platform/fx1/fx1_isp_iq_loader.h
?? neon-mdf/components/driver/isp/platform/fx1/fx1_isp_iq_tables.c
?? neon-mdf/components/driver/isp/platform/fx1/fx1_isp_profile.h
?? neon-mdf/components/neon_camera_runtime/algorithms/fpt_iq_adapter.c
?? neon-mdf/components/neon_camera_runtime/include/neon_camera_feedback.h
?? neon-mdf/components/neon_camera_runtime/src/camera_feedback.c
?? neon-mdf/tests/camera_hal/fx1_iq_loader_probe.c
```
