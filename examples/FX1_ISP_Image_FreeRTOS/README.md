Entry point này dùng chung camera runtime/service và source streaming của `../FX1_ISP_Image/`.
Không còn run-one-frame, CSR profile blob hoặc service ISP riêng.
Chạy `cmake --preset FX1 -B /tmp/fx1_isp_image_freertos` rồi `cmake --build /tmp/fx1_isp_image_freertos`.
AEC/AWB/AF closed-loop và full IQ chưa nghiệm thu; xem `../../guide/FX1_CAMERA_RUNTIME_PROGRESS.md`.
