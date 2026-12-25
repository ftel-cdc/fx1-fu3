# neon_overlay: box và nhãn trên khung I420

CPU vẽ hình chữ nhật và nhãn ngắn (font 5x7, `A-Z 0-9 % - .`) thẳng vào khung I420 trước khi encoder H.264 đọc. Không cấp
phát, không trạng thái; ghi theo word nên dùng được trên DDR không cache. API: `neon_overlay.h`; CMake:
`include(cmake/neon_overlay.cmake)`, `neon_mdf_add_overlay()`, link `neon_mdf::overlay`. Test: `tests/host/run_host_test.sh`.
