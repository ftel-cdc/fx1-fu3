/* CH0 at 1280x720 (CONFIG_CAM_STREAM_ISP_720P): the profile passes the 3A's own geometry check, the session's, and the
 * table loader's for every new gain; the backend programs resizer and strides. Register model of the ISP host tests. */
#define main native_algorithm_tests_unused
#include "native_tests.c"
#undef main
#include "isp/neon_isp_claim.h"
#define CHECK(expr) assert(expr)
#include "host/isp_runtime_mmio.h"
#include <stdio.h>

#define OUT_W 1280u
#define OUT_H 720u
#define SCALE_720P 6u /* cam_isp.h CAM_RESIZER_SCALE */

static isp_mmio_t mmio;
static fx1_isp_backend_t backend;

/* The model has no scaler: the size register follows the preset. */
static void resizer_write(void *user, uint32_t offset, uint32_t value)
{
    isp_mmio_t *m = user;
    mmio_write(user, offset, value);
    if (offset == R(RESIZER_CTRL) && value == ((SCALE_720P << 3) | 5u)) {
        m->reg[R(RESIZER_OUT_W) / 4] = OUT_W;
        m->reg[R(RESIZER_OUT_H) / 4] = OUT_H;
    }
}

static int start(uint32_t stride_constraint)
{
    fpga_profile(&p);
    p.iq.output.y_stride_bytes = p.iq.output.uv_stride_bytes = (uint16_t)stride_constraint;
    return test_native_init(&n, &p);
}

int main(void)
{
    (void)mmio_retire;
    assert(!start(OUT_W)); /* board 2026-12-25: "IQ profile or 3A package rejected" */
    assert(start(0u));
    install_gain_fixture(&n);
    assert(native_gain_iq(&n, 256, &p));
    neon_isp_session_config_t config = test_geometry(&p);
    config.stream_drop = true;
    config.y_stride = config.uv_stride = OUT_W;
    for (unsigned i = 0; i < 4; ++i) {
        const uint32_t base = 0x90000000u + i * 0x400000u;
        config.outputs[i].y = (neon_isp_session_span_t){base, OUT_W * OUT_H};
        config.outputs[i].uv = (neon_isp_session_span_t){base + OUT_W * OUT_H, OUT_W * OUT_H / 2u};
    }
    assert(fx1_isp_iq_valid(&p) && fx1_isp_iq_geometry(&p, &config));

    mmio_init(&mmio);
    fx1_isp_backend_port_t port = mmio_port(&mmio);
    port.io.write = resizer_write;
    assert(fx1_isp_backend_init(&backend, &port) == NEON_CAMERA_OK);
    backend.ch1_only = false;
    backend.ch2_rgb = false;
    backend.ch0_scale = SCALE_720P;
    backend.ch0_out_width = OUT_W;
    backend.ch0_out_height = OUT_H;
    const neon_isp_session_backend_t *ops = fx1_isp_backend_ops();
    assert(ops->claim(&backend, &backend) == NEON_CAMERA_OK);
    mmio.owner = &backend;
    neon_isp_session_profile_t baseline = {&p, sizeof(p), 1};
    assert(ops->begin(&backend, &config, &baseline) == NEON_CAMERA_PENDING);
    mmio_recovery_done(&mmio, 0);
    neon_isp_session_observation_t o;
    for (unsigned i = 0; i < 512 && !(mmio.reg[R(TUNE_STATUS) / 4] & M(TUNE_STATUS_PENDING)); ++i) {
        (void)ops->poll(&backend, &o);
        assert(!(o.flags & NEON_ISP_OBS_FAULT));
    }
    for (unsigned i = 0; i < 16 && !backend.outputs_armed; ++i) {
        (void)ops->poll(&backend, &o);
        assert(!(o.flags & NEON_ISP_OBS_FAULT));
    }
    assert(backend.outputs_armed);
    assert(mmio.reg[R(RESIZER_CTRL) / 4] == 0x35u && mmio.reg[R(CH0_CROP_CTRL) / 4] == 0u);
    assert(mmio.reg[R(ODMA_Y_STRIDE) / 4] == OUT_W && mmio.reg[R(ODMA_UV_STRIDE) / 4] == OUT_W);
    assert(mmio.reg[R(COMMON_FRAME_WIDTH) / 4] == WIDTH && mmio.reg[R(COMMON_FRAME_HEIGHT) / 4] == HEIGHT);

    static const uint32_t gains[] = {256u, 512u, 1024u, 4096u, 8192u}; /* AEC while streaming */
    for (unsigned i = 0; i < sizeof(gains) / sizeof(gains[0]); ++i) {
        assert(native_gain_iq(&n, gains[i], &p));
        assert(fx1_isp_iq_geometry(&p, &config));
    }
    puts("PASS CH0 1280x720: 3A profile, session geometry, resizer and strides, 5 gains");
    return 0;
}
