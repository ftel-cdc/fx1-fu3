/*
 * Cấu hình thống kê lấy nét legacy; chưa triển khai thuật toán AF hay lệnh chạy thấu kính.
 * Khai báo API và cấu trúc dữ liệu.
 */
#ifndef FTEL_ISP_AF_H
#define FTEL_ISP_AF_H

#include <stdbool.h>
#include "isp/ftel_isp_v1.h"

/* Chỉ cấu hình thống kê AF: legacy dùng Sobel cố định, lưới đều 4x4. Các trường tương thích lens/search/metric/zone mask không tác động xử lý. */
typedef struct {
    bool enable;
    uint32_t context_id;
} isp_ftel_af_config_t;

void isp_ftel_hal_af_get_default_config(isp_ftel_af_config_t *cfg);
isp_status_t isp_ftel_hal_af_validate_config(const isp_ftel_af_config_t *cfg);
isp_status_t isp_ftel_hal_af_configure(isp_ftel_v1_t *device, const isp_ftel_af_config_t *cfg);

#endif
