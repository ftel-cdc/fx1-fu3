/* Host live MMIO contract test for Vp1902IspBridge (CH2-only RGB888, CH2_ODMA_BUF_DONE/FREE lock/unlock, CSR Frame ID). */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "Vp1902IspBridge.h"
#include "isp/neon_isp_claim.h"

#define CHECK(expr) assert(expr)
#include "host/isp_runtime_mmio.h"

static isp_mmio_t g_mmio;
static uint32_t g_cycles;
static uint32_t g_ch2_done_writes;
static uint32_t g_ch2_free_writes;
static uint32_t g_last_ch2_done_w1c;

static uint32_t host_cycles(void *u)
{
    (void)u;
    g_cycles += 1000u;
    return g_cycles;
}

static uint32_t host_rd(void *u, uint32_t off)
{
    return mmio_read(u, off);
}

static void host_wr(void *u, uint32_t off, uint32_t val)
{
    isp_mmio_t *m = (isp_mmio_t *)u;
    if (off == R(COMMON_CTRL) && (val & M(COMMON_CTRL_SOFT_RST))) {
        ++m->reg[R(COMMON_RECOVERY_SEQUENCE) / 4];
        mmio_recovery_done(m, 0u);
        return;
    }
    if (off == R(DMA_CTRL) && (val & M(DMA_CTRL_SOFT_RESET))) {
        mmio_write(u, off, val);
        /* Immediately complete recovery so single-threaded init/stop progresses deterministically. */
        mmio_recovery_done(m, 0u);
        return;
    }
    if (off == R(CH2_ODMA_BUF_DONE)) {
        ++g_ch2_done_writes;
        g_last_ch2_done_w1c = val;
        m->reg[off / 4] &= ~val;
        return;
    }
    if (off == R(CH2_ODMA_BUF_FREE)) {
        /* After initial arm (0xF), every W1S FREE MUST follow matching W1C DONE with DONE cleared! */
        if (g_ch2_free_writes > 0u) {
            assert(g_last_ch2_done_w1c == val);
            assert((m->reg[R(CH2_ODMA_BUF_DONE) / 4] & val) == 0u);
        }
        ++g_ch2_free_writes;
        m->reg[off / 4] |= val;
        return;
    }
    if (off == R(CH2_RESIZER_CTRL) && val == 0x85u) {
        m->reg[off / 4] = val;
        m->reg[R(CH2_GEOMETRY_STATUS) / 4] = M(CH2_GEOMETRY_STATUS_VALID);
        m->reg[R(CH2_RESIZER_OUT_W) / 4] = 640u;
        m->reg[R(CH2_RESIZER_OUT_H) / 4] = 640u;
        return;
    }
    mmio_write(u, off, val);
}

static void host_bar(void *u) { (void)u; }

static void retire_ch2_frame(isp_mmio_t *m, uint8_t slot, uint32_t frame_id, uint32_t profile_id)
{
    /* Hardware ODMA only writes into a slot whose CH2_ODMA_BUF_FREE bit is 1! */
    assert((m->reg[R(CH2_ODMA_BUF_FREE) / 4] & (1u << slot)) != 0u);
    m->reg[R(CH2_ODMA_BUF_FREE) / 4] &= ~(1u << slot);
    m->reg[R(CH2_ODMA_BUF_DONE) / 4] |= (1u << slot);
    m->reg[R(TUNE_CH2_BUF0_FRAME) / 4 + slot] = frame_id;
    m->reg[R(TUNE_CH2_BUF0_PROFILE) / 4 + slot] = profile_id;
    m->reg[R(CH2_ODMA_BUF_TS0) / 4 + slot] = frame_id;
    m->reg[R(CH2_ODMA_BUF_SOF_TS0) / 4 + slot] = frame_id * 100u;
    m->reg[R(CH2_ODMA_BUF_EOF_TS0) / 4 + slot] = frame_id * 100u + 50u;
    ++m->reg[R(CH2_ODMA_FRAME_COUNT) / 4];
    ++m->reg[R(INPUT_STREAM_FRAME_COUNT) / 4];
}

static void run_isp_contract_for_ver(uint32_t ver_id)
{
    mmio_init(&g_mmio);
    g_mmio.reg[R(COMMON_VER_ID) / 4] = ver_id;
    g_mmio.reg[R(TUNE_REV) / 4] = ver_id;
    g_cycles = 0u;
    g_ch2_done_writes = 0u;
    g_ch2_free_writes = 0u;

    Vp1902IspPort port = {
        .io = {&g_mmio, host_rd, host_wr, host_bar},
        .cycles = host_cycles,
        .cycles_user = NULL,
        .cpu_hz = 100000000u,
        .ch2_rgb_base = 0xD1000000u,
        .ch2_rgb_stride = 0x0012C000u,
    };

    Vp1902IspBridge br;
    assert(vp1902_isp_init(&br, &port) == 0);
    assert(br.started);
    assert(br.fault == 0u);

    /* Verify CH2-only VP_MIRROR setup: OUTPUT_ENABLE == 4, 4 slots 0xD1000000..0xD14AFFFF (end 0xD14B0000) */
    assert(g_mmio.reg[R(OUTPUT_ENABLE) / 4] == 4u);
    assert(g_mmio.reg[R(CH2_ODMA_BUF_FREE) / 4] == 0xFu);
    assert(g_mmio.reg[R(CH2_ODMA_BUF_DONE) / 4] == 0x0u);
    const uint32_t expected_slots[4] = {0xD1000000u, 0xD112C000u, 0xD1258000u, 0xD1384000u};
    for (unsigned i = 0u; i < 4u; ++i) {
        assert(g_mmio.reg[(R(CH2_ODMA_Y_ADDR_L0) + 16u * i) / 4] == expected_slots[i]);
    }

    /* Idle pump test: retiring a frame while idle immediately returns slot via DONE W1C + FREE W1S */
    retire_ch2_frame(&g_mmio, 0u, 5u, 1u);
    vp1902_isp_pump(&br);
    assert(g_mmio.reg[R(CH2_ODMA_BUF_DONE) / 4] == 0x0u);
    assert(g_mmio.reg[R(CH2_ODMA_BUF_FREE) / 4] == 0xFu);
    assert(br.last_frame_id == 5u);

    /* Multi-frame burst test: retire frames 10, 11, 12 in slots 1, 2, 3 -> acquire_latest MUST:
     *   1) Pick newest frame_id=12 (slot 3) from CSR TUNE_CH2_BUF3_FRAME
     *   2) Auto-recycle stale slots 1 & 2 via CH2_ODMA_BUF_DONE W1C + CH2_ODMA_BUF_FREE W1S
     *   3) LOCK slot 3: CH2_ODMA_BUF_DONE bit3 == 1 AND CH2_ODMA_BUF_FREE bit3 == 0! */
    retire_ch2_frame(&g_mmio, 1u, 10u, 1u);
    retire_ch2_frame(&g_mmio, 2u, 11u, 1u);
    retire_ch2_frame(&g_mmio, 3u, 12u, 1u);

    Vp1902IspFrame fr;
    assert(vp1902_isp_acquire_latest(&br, 1000000u, &fr) == 0);
    assert(fr.slot == 3u);
    assert(fr.frame_id == 12u);
    assert(fr.rgb_addr == 0xD1384000u);
    assert(fr.rgb_bytes == 1228800u);
    assert(fr.recycled_stale == 2u);
    /* Slot 3 is strictly LOCKED while consumer reads it */
    assert((g_mmio.reg[R(CH2_ODMA_BUF_DONE) / 4] & (1u << 3)) != 0u);
    assert((g_mmio.reg[R(CH2_ODMA_BUF_FREE) / 4] & (1u << 3)) == 0u);
    /* Stale slots 1 & 2 were already returned to ISP ODMA */
    assert((g_mmio.reg[R(CH2_ODMA_BUF_FREE) / 4] & 0x7u) == 0x7u);

    /* While slot 3 is locked, a new frame arrives in slot 0 and gets pumped -> slot 3 MUST stay locked! */
    retire_ch2_frame(&g_mmio, 0u, 13u, 1u);
    vp1902_isp_pump(&br);
    assert((g_mmio.reg[R(CH2_ODMA_BUF_DONE) / 4] & (1u << 3)) != 0u);
    assert((g_mmio.reg[R(CH2_ODMA_BUF_FREE) / 4] & (1u << 3)) == 0u);
    assert((g_mmio.reg[R(CH2_ODMA_BUF_FREE) / 4] & (1u << 0)) != 0u);

    /* Now unlock slot 3 -> CH2_ODMA_BUF_DONE bit3 clears to 0 AND CH2_ODMA_BUF_FREE bit3 sets to 1! */
    assert(vp1902_isp_release_frame(&br, &fr) == 0);
    assert((fr.done_csr_released & (1u << 3)) == 0u);
    assert((fr.free_csr_released & (1u << 3)) != 0u);
    assert(g_mmio.reg[R(CH2_ODMA_BUF_DONE) / 4] == 0x0u);
    assert(g_mmio.reg[R(CH2_ODMA_BUF_FREE) / 4] == 0xFu);

    /* Status snapshot & clean stop / ownership release */
    Vp1902IspStatus st;
    vp1902_isp_get_status(&br, &st);
    assert(st.started && st.output_enable == 4u && st.total_frames == 5u);
    assert(st.common_ver_id == ver_id && st.tune_rev == ver_id);
    assert(vp1902_isp_stop(&br));
    assert(!br.started);
    assert(neon_isp_device_available_to(&br));
}

int main(void)
{
    (void)mmio_port;
    (void)mmio_admit;
    (void)mmio_retire;

    /* Verify BOTH ISP v1.07 (0x00010007) and ISP v1.08 (0x00010008, profile2_1812 PDI) pass cleanly. */
    run_isp_contract_for_ver(0x00010007u);
    run_isp_contract_for_ver(0x00010008u);

    /* Verify unsupported ISP versions (0x00010006, 0x00010009) are still strictly rejected. */
    const uint32_t bad_vers[2] = {0x00010006u, 0x00010009u};
    for (unsigned i = 0u; i < 2u; ++i) {
        mmio_init(&g_mmio);
        g_mmio.reg[R(COMMON_VER_ID) / 4] = bad_vers[i];
        Vp1902IspPort port = {
            .io = {&g_mmio, host_rd, host_wr, host_bar},
            .cycles = host_cycles,
            .cycles_user = NULL,
            .cpu_hz = 100000000u,
            .ch2_rgb_base = 0xD1000000u,
            .ch2_rgb_stride = 0x0012C000u,
        };
        Vp1902IspBridge br;
        assert(vp1902_isp_init(&br, &port) == -3);
        assert(br.fault == 0xF101u);
        assert(!br.started);
    }

    printf("PASS vp1902_isp_host_tests (ISP v1.07 + v1.08 accepted, unsupported rejected; "
           "CH2-only init, CSR frame ID latest=12, stale recycle=2, DONE/FREE lock/unlock verified, clean stop)\n");
    return 0;
}
