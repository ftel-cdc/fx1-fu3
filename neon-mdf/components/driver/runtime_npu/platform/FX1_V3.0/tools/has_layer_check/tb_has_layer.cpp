// tb_has_layer.cpp -- HAS_CONV2D layers of a compiled model on has::HasNpuTop alone, without the VP.
//
// Each job line is one layer, extracted from a fragment .nsm by fx1_tools/verification/has_layer_check.py:
//   <op> <dir> in_c in_h in_w out_c out_h out_w k stride tile_cout tile_h tile_w tile_cin y_used act flags seed
// <dir> holds the layer's real w.bin (SAURIA order), bias.bin, scale.bin, shift.bin, lut.bin and params.txt
// ("zp_in zp_out"); in_h / in_w are the padded input the runtime stages. The input tensor is random int8 (seed).
//
// Everything that decides HasNpuTop's behaviour is the VP's (components/npu_tlm):
//   - HasNpuTop built through core_rtl/npu_top.h (same macro set) with the Recommended profile;
//   - 1.25 ns clock (npu0 in vp_fx1_full_soc_top.cpp) and set_clock_period() as core_rtl/npu_top.h derives it;
//   - DRAM image of 256 MiB (RAM 0x80000000..), staging area at offset 0x10000000 (core_rtl default);
//   - operands staged at the window offset 0x0B000000 (FX1_HAS_WIN_BASE) in NPUV4Runtime::triggerHasConv()
//     order and alignment; registers written in npu_has_gemm_conv() order (bsp_ext/npu_v4_native_driver.c).
// All job lines of one file run back-to-back on ONE HasNpuTop instance (state carries over, as in the VP).
// One "RESULT ..." line per layer; exit code 0 when every layer retired without error, deadlock or framing error.
// Measured: the cycle count equals the VP's [Graph] npu_cycles minus 94..98 on every YOLOv8m layer.
#include <systemc.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>
#include "npu_top.h"   // core_rtl: defines SAURIA_CORE_BACKEND_RTL_REF / FX1_A3_SRAM_BACKDOOR_LOAD and includes has_npu_top.h

using namespace has;

namespace
{
    constexpr uint32_t kRamBytes = 0x10000000u;   // npu_tlm.cpp kRamSize
    constexpr uint32_t kStaging = 0x10000000u;    // core_rtl/npu_top.h staging_base_
    constexpr uint32_t kWindow = 0x0B000000u;     // FX1_HAS_WIN_BASE - kRamBase (FX1V42Regs.h)
    constexpr double kClkNs = 1.25;               // npu0 core clock (vp_fx1_full_soc_top.cpp)

    struct Job
    {
        int op{-1};
        std::string dir;
        uint32_t in_c{0}, in_h{0}, in_w{0}, out_c{0}, out_h{0}, out_w{0}, k{1}, stride{1};
        uint32_t tile_cout{0}, tile_h{0}, tile_w{0}, tile_cin{0}, y_used{0}, act{0}, flags{0}, seed{1};
    };

    bool parse_job(const char *line, Job &j)
    {
        char dir[512];
        const int n = std::sscanf(line, "%d %511s %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u", &j.op, dir, &j.in_c, &j.in_h,
                                  &j.in_w, &j.out_c, &j.out_h, &j.out_w, &j.k, &j.stride, &j.tile_cout, &j.tile_h, &j.tile_w,
                                  &j.tile_cin, &j.y_used, &j.act, &j.flags, &j.seed);
        if (n != 18) return false;
        j.dir = dir;
        return true;
    }

    bool load(const std::string &path, std::vector<uint8_t> &dram, uint32_t dst, uint32_t n)
    {
        std::FILE *f = std::fopen(path.c_str(), "rb");
        const bool ok = f && std::fread(&dram[dst], 1, n, f) == n;
        if (f) std::fclose(f);
        if (!ok) std::fprintf(stderr, "[tb_has_layer] cannot read %u bytes of %s\n", n, path.c_str());
        return ok;
    }
}

SC_MODULE(TbHasLayer)
{
    sc_in<bool> clk{"clk"};
    sc_signal<bool> rstn{"rstn"}, wren{"wren"}, rden{"rden"}, irq{"irq"}, done{"done"}, deadlock{"deadlock"};
    sc_signal<uint32_t> addr{"addr"};
    sc_signal<sauria::host_data_t> wdata{"wdata"}, rdata{"rdata"};
    sc_signal<sauria::host_mask_t> wmask{"wmask"};
    HasNpuTop *dut{nullptr};
    std::vector<Job> jobs;
    std::string dump_dir;
    std::vector<uint8_t> dram;
    int rc{0};

    void wr(uint32_t a, uint32_t v)
    {
        sauria::host_data_t d; sauria::host_mask_t m;
        d[0] = double(v); m.data.fill(true);
        addr.write(a); wdata.write(d); wmask.write(m); wren.write(true); rden.write(false);
        wait(); wren.write(false); wait();
    }
    uint32_t rd(uint32_t a)
    {
        addr.write(a); rden.write(true); wren.write(false);
        wait(); wait();
        const uint32_t v = uint32_t(rdata.read()[0]);
        rden.write(false); wait();
        return v;
    }

    // One layer, staged and programmed exactly like NPUV4Runtime::triggerHasConv() + npu_has_gemm_conv().
    bool run_layer(const Job &j)
    {
        namespace M = has::mmio;
        const uint32_t K = j.in_c * j.k * j.k, oc4 = j.out_c * 4u, out_bytes = j.out_c * j.out_h * j.out_w;
        auto a64 = [](uint32_t v) { return (v + 63u) & ~63u; };
        uint32_t off = 0;
        const uint32_t in_off = off;  off = a64(off + j.in_c * j.in_h * j.in_w);
        const uint32_t w_off = off;   off = a64(off + j.out_c * K);
        const uint32_t b_off = off;   off = a64(off + oc4);
        const uint32_t sc_off = off;  off = a64(off + oc4);
        const uint32_t sh_off = off;  off = a64(off + oc4);
        const uint32_t lut_off = off; off = a64(off + 256u);
        const uint32_t out_off = off; off = a64(off + out_bytes);
        if (off > 0x01000000u) { std::printf("RESULT op=%d rc=5 error=window_too_large bytes=%u\n", j.op, off); return false; }
        std::fill(dram.begin() + kWindow, dram.begin() + kWindow + off, 0);
        std::mt19937 rng(j.seed);
        for (uint32_t i = 0; i < j.in_c * j.in_h * j.in_w; i++) dram[kWindow + in_off + i] = uint8_t(rng());
        int zp_in = 0, zp_out = 0;
        if (!load(j.dir + "/w.bin", dram, kWindow + w_off, j.out_c * K) || !load(j.dir + "/bias.bin", dram, kWindow + b_off, oc4) ||
            !load(j.dir + "/scale.bin", dram, kWindow + sc_off, oc4) || !load(j.dir + "/shift.bin", dram, kWindow + sh_off, oc4) ||
            !load(j.dir + "/lut.bin", dram, kWindow + lut_off, 256u))
        { std::printf("RESULT op=%d rc=5 error=missing_layer_data\n", j.op); return false; }
        if (std::FILE *f = std::fopen((j.dir + "/params.txt").c_str(), "r"))
        {
            if (std::fscanf(f, "%d %d", &zp_in, &zp_out) != 2) zp_out = 0;
            std::fclose(f);
        }

        const uint64_t tiles0 = dut->st.tiles, dl0 = dut->st.core_deadlocks, fr0 = dut->st.framing_errors, cyc0 = dut->st.cycles;
        const uint32_t retired0 = rd(M::RETIRED);
        wr(M::STATUS, 0);
        wr(M::IN_ADDR, kWindow + in_off); wr(M::W_ADDR, kWindow + w_off); wr(M::OUT_ADDR, kWindow + out_off);
        wr(M::BIAS_ADDR, kWindow + b_off);
        wr(M::KH, j.k); wr(M::KW, j.k); wr(M::STRIDE, j.stride); wr(M::PAD, 0); wr(M::ACT_TYPE, j.act); wr(M::HAS_SKIP, 0);
        auto ext = [&](int i, uint32_t v) { wr(M::EXT_BASE + 4u * uint32_t(i), v); };
        ext(M::X_IN_C, j.in_c); ext(M::X_IN_H, j.in_h); ext(M::X_IN_W, j.in_w);
        ext(M::X_OUT_C, j.out_c); ext(M::X_OUT_H, j.out_h); ext(M::X_OUT_W, j.out_w);
        ext(M::X_TILE_COUT, j.tile_cout); ext(M::X_TILE_H, j.tile_h); ext(M::X_TILE_W, j.tile_w);
        ext(M::X_SCALE_ADDR, kWindow + sc_off); ext(M::X_SHIFT_ADDR, kWindow + sh_off);
        if (j.act) ext(M::X_LUT_ADDR, kWindow + lut_off);
        ext(M::X_ZP_OUT, uint32_t(zp_out)); ext(M::X_FLAGS, j.flags);
        if (j.tile_cin && j.tile_cin < j.in_c) ext(M::X_TILE_CIN, j.tile_cin);
        if (j.y_used) ext(M::X_Y_USED, j.y_used);
        wr(M::PUSH_A, 0x12);
        while (rd(M::RETIRED) == retired0) wait(1000);
        const uint32_t st = rd(M::STATUS);
        const uint64_t tiles = dut->st.tiles - tiles0, dl = dut->st.core_deadlocks - dl0, fr = dut->st.framing_errors - fr0;
        const bool ok = (st & 4u) == 0 && dl == 0 && fr == 0;
        std::printf("RESULT op=%d rc=%d status=0x%08x tiles=%llu cycles=%llu deadlocks=%llu framing=%llu\n", j.op, ok ? 0 : 4, st,
                    (unsigned long long)tiles, (unsigned long long)(dut->st.cycles - cyc0), (unsigned long long)dl,
                    (unsigned long long)fr);
        std::fflush(stdout);
        if (!dump_dir.empty())
        {
            const std::string p = dump_dir + "/op" + std::to_string(j.op) + "_out.bin";
            if (std::FILE *f = std::fopen(p.c_str(), "wb")) { std::fwrite(&dram[kWindow + out_off], 1, out_bytes, f); std::fclose(f); }
        }
        return ok;
    }

    void run()
    {
        rstn.write(false); wait(10); rstn.write(true); wait(5);
        for (const Job &j : jobs)
            if (!run_layer(j)) { rc = 4; break; }
        sc_stop();
    }

    SC_HAS_PROCESS(TbHasLayer);
    explicit TbHasLayer(sc_module_name n) : sc_module(n)
    {
        const Profile prof = Profile::Recommended;   // core_rtl/npu_top.h default (SAURIA_CORE_RTL_PROFILE unset)
        dut = new HasNpuTop("rtl", profile_knobs(prof, Knobs::from_env()));
        dut->apply_profile(prof);
        dut->set_clock_period(sc_time(kClkNs, SC_NS));
        dut->i_clk(clk); dut->i_rstn(rstn);
        dut->i_host_addr(addr); dut->i_host_wren(wren); dut->i_host_rden(rden);
        dut->i_host_wdata(wdata); dut->i_host_wmask(wmask); dut->o_host_rdata(rdata);
        dut->o_irq(irq); dut->o_done(done); dut->o_deadlock(deadlock);
        dram.assign(kRamBytes, 0);
        dut->set_dram(&dram);
        dut->set_staging_base(kStaging);
        SC_THREAD(run);
        sensitive << clk.pos();
    }
    ~TbHasLayer() { delete dut; }
};

int sc_main(int argc, char *argv[])
{
    sc_report_handler::set_actions("/IEEE_Std_1666/deprecated", SC_DO_NOTHING);
    if (argc < 2) { std::fprintf(stderr, "usage: %s <jobs.txt> [dump_dir]\n", argv[0]); return 2; }
    std::FILE *jf = std::fopen(argv[1], "r");
    if (!jf) { std::fprintf(stderr, "[tb_has_layer] cannot open %s\n", argv[1]); return 2; }
    sc_clock clk("clk", kClkNs, SC_NS);
    TbHasLayer tb("tb");
    char line[1024];
    while (std::fgets(line, sizeof line, jf))
    {
        Job j;
        if (line[0] != '#' && parse_job(line, j)) tb.jobs.push_back(j);
    }
    std::fclose(jf);
    if (tb.jobs.empty()) { std::fprintf(stderr, "[tb_has_layer] no job in %s\n", argv[1]); return 2; }
    if (argc > 2) tb.dump_dir = argv[2];
    tb.clk(clk);
    sc_start();
    return tb.rc;
}
