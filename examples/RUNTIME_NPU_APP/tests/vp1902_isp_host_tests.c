/* Host live MMIO contract test for Vp1902IspBridge (CH2-only RGB888, CH2_ODMA_BUF_DONE/FREE lock/unlock, CSR Frame ID). */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "Vp1902Isp3a.h"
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

static void run_isp_contract_for_ver(uint32_t ver_id, bool with_native_3a)
{
    mmio_init(&g_mmio);
    g_mmio.reg[R(COMMON_VER_ID) / 4] = ver_id;
    g_mmio.reg[R(TUNE_REV) / 4] = ver_id;
    /* Simulate residual resident monitor state with CH1 enabled before takeover/init. */
    g_mmio.reg[R(OUTPUT_ENABLE) / 4] = 6u;
    g_mmio.reg[R(CH1_CROP_CTRL) / 4] = 1u;
    g_mmio.reg[R(CH1_RESIZER_CTRL) / 4] = 0x85u;
    g_cycles = 0u;
    g_ch2_done_writes = 0u;
    g_ch2_free_writes = 0u;

    static Vp1902Isp3a s_3a;
    static fx1_isp_profile_t s_prof;
    if (with_native_3a) {
        vp1902_isp_fill_baseline_profile(&s_prof);
        assert(vp1902_isp_3a_init(&s_3a, &s_prof, false));
        /* Verify tuned IMX274 IQ blocks match FX1_MIPI_ISP_UART contract! */
        Vp1902Isp3aStatus qst;
        vp1902_isp_3a_get_status(&s_3a, &s_prof, &qst);
        assert(qst.ready && !qst.tpg_mode);
        assert(s_prof.statistics.engines == 3u); /* AEC 16x16 + AWB 16x16 enabled */
        assert(qst.wb_en == 1u && qst.wb_green_q8 == 256u && qst.wb_red_q8 > 0u && qst.wb_blue_q8 > 0u);
        assert(qst.blc_en == 1u);
        assert(qst.nr_en == 1u && qst.nr_l1_ll > 0u && qst.nr_l2_ll > 0u && qst.nr_l3_ll > 0u);
        assert(qst.cnf_en == 1u && qst.cnf_mas_valid == 1u);
        assert(qst.ee_en == 1u);
        assert(qst.ccm_en == 1u && qst.lsc_en == 1u && qst.gamma_en == 1u);
        printf("  IMX274_3A_STARTUP stats_eng=%u WB(en=%u R=%u G=%u B=%u) BLC(en=%u ped=%u ofs=%u/%u/%u/%u) "
               "2DNR(en=%u m=%u lv=%u L1=%u L2=%u L3=%u) CNF(en=%u mas=%u rad=%u eps=%u bld=%u) "
               "EE(en=%u a=%u b=%u act=%u con=%u rad=%u) CCM=%u LSC=%u GAMMA=%u GTM=%u BPC=%u\n",
               s_prof.statistics.engines, qst.wb_en, qst.wb_red_q8, qst.wb_green_q8, qst.wb_blue_q8,
               qst.blc_en, qst.blc_pedestal, qst.blc_ofs[0], qst.blc_ofs[1], qst.blc_ofs[2], qst.blc_ofs[3],
               qst.nr_en, qst.nr_mode, qst.nr_levels, qst.nr_l1_ll, qst.nr_l2_ll, qst.nr_l3_ll,
               qst.cnf_en, qst.cnf_mas_valid, qst.cnf_radius, qst.cnf_gf_eps, qst.cnf_blend_q8,
               qst.ee_en, qst.ee_alpha_q15, qst.ee_beta_q15, qst.ee_act_en, qst.ee_con_en, qst.ee_rad_en,
               qst.ccm_en, qst.lsc_en, qst.gamma_en, qst.gtm_en, qst.bpc_en);
    }

    Vp1902IspPort port = {
        .io = {&g_mmio, host_rd, host_wr, host_bar},
        .cycles = host_cycles,
        .cycles_user = NULL,
        .cpu_hz = 100000000u,
        .ch2_rgb_base = 0xD1000000u,
        .ch2_rgb_stride = 0x0012C000u,
        .initial_profile = with_native_3a ? &s_prof : NULL,
        .on_observation = NULL,
        .obs_user = NULL,
    };

    Vp1902IspBridge br;
    assert(vp1902_isp_init(&br, &port) == 0);
    assert(br.started);
    assert(br.fault == 0u);

    /* Verify CH2-only VP_MIRROR setup: OUTPUT_ENABLE == 4 (CH0=0, CH1=0, CH2=1), CH1 completely off */
    assert(g_mmio.reg[R(OUTPUT_ENABLE) / 4] == 4u);
    assert(g_mmio.reg[R(CH1_CROP_CTRL) / 4] == 0u);
    assert(g_mmio.reg[R(CH1_RESIZER_CTRL) / 4] == 0u);
    assert(g_mmio.reg[R(CH1_ODMA_BUF_FREE) / 4] == 0u);
    assert(g_mmio.reg[R(CH1_ODMA_BUF_DONE) / 4] == 0u);
    assert(g_mmio.reg[R(CH2_ODMA_BUF_FREE) / 4] == 0xFu);
    assert(g_mmio.reg[R(CH2_ODMA_BUF_DONE) / 4] == 0x0u);
    const uint32_t expected_slots[4] = {0xD1000000u, 0xD112C000u, 0xD1258000u, 0xD1384000u};
    for (unsigned i = 0u; i < 4u; ++i) {
        assert(g_mmio.reg[(R(CH2_ODMA_Y_ADDR_L0) + 16u * i) / 4] == expected_slots[i]);
    }

    if (with_native_3a) {
        /* Verify hardware ISP MMIO CSRs programmed by fx1_isp_iq_load + fx1_isp_iq_tables
         * match FX1_MIPI_ISP_UART 1:1 for AWB, WB, BLC, 2DNR, CNF, and Sharpness (EE)! */
        assert(g_mmio.reg[R(AEC_CTRL) / 4] == 1u);
        assert((g_mmio.reg[R(AWB_CTRL) / 4] & 1u) == 1u);
        assert(g_mmio.reg[R(WB_CTRL) / 4] == 1u);
        assert(g_mmio.reg[R(WB_GAIN_R) / 4] == 425u);
        assert(g_mmio.reg[R(WB_GAIN_G) / 4] == 256u);
        assert(g_mmio.reg[R(WB_GAIN_B) / 4] == 420u);
        assert(g_mmio.reg[R(BLC_CTRL) / 4] == 1u);
        assert(g_mmio.reg[R(BLC_OFS_G0_DFT) / 4] == 200u);
        assert(g_mmio.reg[R(NR_2D_CTRL) / 4] == 1u);
        assert(g_mmio.reg[R(TUNE_NR_LL_SCALE) / 4] == 128u);
        assert(g_mmio.reg[R(TUNE_NR_L2_LL_SCALE) / 4] == 256u);
        assert(g_mmio.reg[R(TUNE_NR_L3_LL_SCALE) / 4] == 256u);
        assert(g_mmio.reg[R(CNF_CTRL) / 4] == 5u);
        assert(g_mmio.reg[R(CNF_GF_EPS) / 4] == (50u | (2u << 16)));
        assert(g_mmio.reg[R(TUNE_CNF_BLEND) / 4] == 192u);
        assert((g_mmio.reg[R(EE_CTRL) / 4] & 1u) == 1u);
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
    assert(st.ch1_frame_count == 0u && st.ch1_buf_done == 0u && st.ch1_buf_free == 0u);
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

    /* Verify BOTH ISP v1.07 (0x00010007) and ISP v1.08 (0x00010008, profile2_1812 PDI)
     * with both static baseline and full Native 3A + IMX274 tuned IQ (WB/BLC/2DNR/CNF/EE). */
    run_isp_contract_for_ver(0x00010007u, false);
    run_isp_contract_for_ver(0x00010008u, false);
    run_isp_contract_for_ver(0x00010008u, true);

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

    printf("PASS vp1902_isp_host_tests (ISP v1.07 + v1.08 + Native 3A IMX274 IQ [AWB/WB/BLC/2DNR/CNF/EE] accepted; "
           "CH2-only CH1=0, CSR frame ID latest=12, stale recycle=2, DONE/FREE lock/unlock verified, clean stop)\n");
    return 0;
}
