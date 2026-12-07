#include "yuv_convert_demo.h"
#include "fx1_fw.h"
#include <string.h>

#define SAMPLE_PIXELS 16u
#define GUARD_BYTES 64u
typedef struct {
    uint32_t frame, slot;
    uint64_t ticks;
    neon_camera_yuv_convert_result_t result;
    neon_camera_yuv_convert_report_t report;
    bool has_report, guard_ok;
    uint8_t before_y[SAMPLE_PIXELS], before_uv[2u * SAMPLE_PIXELS];
    uint8_t after_y[SAMPLE_PIXELS], after_u[SAMPLE_PIXELS], after_v[SAMPLE_PIXELS];
} conversion_record_t;
static conversion_record_t records[FRAME_COUNT];

bool yuv_convert_demo_process(unsigned index, uint32_t frame, uint8_t slot,
                              const neon_camera_yuv_convert_config_t *c)
{
    if (index >= FRAME_COUNT) return false;
    conversion_record_t *r = &records[index];
    *r = (conversion_record_t){.frame = frame, .slot = slot};
    neon_camera_i420_layout_t l;
    r->result = neon_camera_i420_layout(c, &l);
    if (r->result != NEON_CAMERA_YUV_CONVERT_OK) return false;
    if (c->width < 2u * SAMPLE_PIXELS || c->frame_bytes - l.frame_bytes < GUARD_BYTES) {
        r->result = NEON_CAMERA_YUV_CONVERT_CAPACITY;
        return false;
    }
    /* Output lease is still held. Capture actual ISP samples before conversion. */
    memcpy(r->before_y, c->frame, sizeof r->before_y);
    memcpy(r->before_uv, c->uv, sizeof r->before_uv);
    memset(c->frame + l.frame_bytes, 0xa5, GUARD_BYTES);
    uint64_t start = fx1_mtime();
    r->result = neon_camera_nv12_to_i420(c, &l, &r->report);
    r->ticks = fx1_mtime() - start;
    r->has_report = r->result == NEON_CAMERA_YUV_CONVERT_OK ||
                    r->result == NEON_CAMERA_YUV_CONVERT_MISMATCH;
    if (!r->has_report) return false;
    memcpy(r->after_y, l.y, sizeof r->after_y);
    memcpy(r->after_u, l.u, sizeof r->after_u);
    memcpy(r->after_v, l.v, sizeof r->after_v);
    r->guard_ok = true;
    for (unsigned i = 0; i < GUARD_BYTES; ++i)
        r->guard_ok &= c->frame[l.frame_bytes + i] == 0xa5;
    return r->result == NEON_CAMERA_YUV_CONVERT_OK && r->guard_ok;
}

static void log_value(void *unused, const char *key, uint64_t value)
{
    (void)unused;
    /* FX1 is RV32 and all descriptor values emitted here fit in 32 bits. */
    fx1_log_hex(key, (uint32_t)value);
}

static void log_bytes_decimal(const char *label, const uint8_t *bytes, unsigned count)
{
    char line[160];
    size_t n = strlen(label);
    if (n + 4u * count + 1u > sizeof line) return;
    memcpy(line, label, n);
    for (unsigned i = 0; i < count; ++i) {
        line[n++] = ' ';
        unsigned value = bytes[i];
        if (value >= 100u) line[n++] = (char)('0' + value / 100u);
        if (value >= 10u) line[n++] = (char)('0' + (value / 10u) % 10u);
        line[n++] = (char)('0' + value % 10u);
    }
    line[n] = '\0';
    fx1_log(line);
}

void yuv_convert_demo_print(unsigned count)
{
    if (count > FRAME_COUNT) count = FRAME_COUNT;
    fx1_log("YUV_SAMPLE_BASE=10");
    for (unsigned i = 0; i < count; ++i) {
        const conversion_record_t *r = &records[i];
        fx1_log_hex("YUV_FRAME", r->frame);
        fx1_log_hex("YUV_SLOT", r->slot);
        fx1_log_hex("CONVERT_STATUS", (uint32_t)(int32_t)r->result);
        if (!r->has_report) continue;
        log_bytes_decimal("NV12_BEFORE_Y", r->before_y, SAMPLE_PIXELS);
        log_bytes_decimal("NV12_BEFORE_UV", r->before_uv, 2u * SAMPLE_PIXELS);
        log_bytes_decimal("I420_AFTER_Y", r->after_y, SAMPLE_PIXELS);
        log_bytes_decimal("I420_AFTER_U", r->after_u, SAMPLE_PIXELS);
        log_bytes_decimal("I420_AFTER_V", r->after_v, SAMPLE_PIXELS);
        neon_camera_yuv_convert_log(&r->report, log_value, NULL);
        fx1_log_hex("CONVERT_GUARD_OK", r->guard_ok ? 1u : 0u);
        fx1_log_hex("CHECKED_CONVERT_TICKS_LO", (uint32_t)r->ticks);
        fx1_log_hex("CHECKED_CONVERT_TICKS_HI", (uint32_t)(r->ticks >> 32));
    }
}
