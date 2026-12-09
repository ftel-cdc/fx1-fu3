Entry point này dùng chung camera runtime/service và source streaming của `../FX1_ISP_Image/`.
Không còn run-one-frame, CSR profile blob hoặc service ISP riêng.
Chạy `cmake --preset FX1 -B /tmp/isp_bayer_ae` rồi `cmake --build /tmp/isp_bayer_ae`.
AEC/AWB/AF closed-loop và full IQ chưa nghiệm thu; xem `../../guide/FX1_CAMERA_RUNTIME_PROGRESS.md`.
