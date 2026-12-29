/**
 * @file mock_h264enc_hal_neon_fx1.c
 * @brief Host replacement of h264enc_hal_neon_fx1.c with a mock encoder (see mock_h264enc.h).
 */
#include <string.h>

#include "fx1_fw.h"
#include "h264enc.h"
#include "h264enc_hal_neon_fx1.h"
#include "mock_h264enc.h"

#define MOCK_COMPLETE_POLLS 3U
#define MOCK_PAYLOAD_BASE 40U /* > 16: no start code in the 16-byte WA1 learning window of a chunk's tail. */

mock_encoder_t mock;

static const uint8_t mock_sps[] = {0x00, 0x00, 0x00, 0x01, 0x67, 0x4d, 0x40, 0x1e, 0x9a, 0x66, 0x0b, 0x13};
static const uint8_t mock_pps[] = {0x00, 0x00, 0x00, 0x01, 0x68, 0xee, 0x3c, 0x80};
static const uint8_t mock_start_code[] = {0x00, 0x00, 0x00, 0x01};
static const uint8_t mock_eos[] = {0x00, 0x00, 0x00, 0x01, 0x0b};
/* First 3 bytes of the slice NAL of each frame type (closed GOP, as h264enc_workaround.h lists them). */
static const uint8_t mock_hdr_i[] = {0x65, 0x88, 0x80};
static const uint8_t mock_hdr_p[] = {0x41, 0x9a, 0x00};
static const uint8_t mock_hdr_b[] = {0x01, 0x9e, 0x00};

void mock_reset(void) {
    memset(&mock, 0, sizeof(mock));
    mock.error_at = -1;
    mock.hang_at = -1;
    mock.perf_miss_at = -1;
}

void mock_dma_event(uint32_t complete, uintptr_t addr, uint32_t bytes, fx1_dma_dir_t dir) {
    (void)addr;
    (void)bytes;
    (void)dir;
    if (complete != 0U) {
        mock.dma_complete_calls++;
    } else {
        mock.dma_prepare_calls++;
    }
}

static uint8_t *mock_ptr(uint32_t dma) {
    return (uint8_t *)(uintptr_t)(dma + mock.dma_base);
}

/* Frame type of sequence index k from the programmed GOP (SPARA0 M/N, SPARA1 frames). */
static char mock_type(uint32_t k) {
    struct h264enc_gop_iter it;
    struct h264enc_frame_info fi;
    uint32_t m = mock.regs[H264ENC_REG_SPARA0 / 4U] & 0xFU;
    uint32_t n = (mock.regs[H264ENC_REG_SPARA0 / 4U] >> 4) & 0xFU;
    uint32_t total = mock.regs[H264ENC_REG_SPARA1 / 4U] & 0xFFFFU;

    if (k >= total || h264enc_gop_iter_init(&it, m, n, total) != H264ENC_OK) {
        return 'I';
    }
    do {
        if (h264enc_gop_iter_next(&it, &fi) != H264ENC_OK) {
            return 'I';
        }
    } while (fi.index < k);
    return fi.type;
}

static const uint8_t *mock_header(char type) {
    return (type == 'P') ? mock_hdr_p : (type == 'B') ? mock_hdr_b : mock_hdr_i;
}

static void mock_put(uint8_t *chunk, uint32_t *pos, const uint8_t *data, uint32_t len, uint32_t to_ideal) {
    memcpy(chunk + *pos, data, len);
    *pos += len;
    if (to_ideal != 0U && mock.ideal_len + len <= MOCK_STREAM_MAX) {
        memcpy(mock.ideal + mock.ideal_len, data, len);
        mock.ideal_len += len;
    }
}

/* Writes the chunk of sequence activation k at NAL and sets STM_LEN. */
static void mock_write_chunk(uint32_t final) {
    const uint32_t k = mock.seq_index;
    const char type = mock_type(k);
    uint8_t *chunk = mock_ptr(mock.regs[H264ENC_REG_NAL / 4U]);
    uint8_t payload[128];
    uint32_t pos = 0U;
    uint32_t length;
    uint32_t residue;
    uint32_t i;

    if (k == 0U) {
        mock_put(chunk, &pos, mock_sps, sizeof(mock_sps), 1U);
        mock_put(chunk, &pos, mock_pps, sizeof(mock_pps), 1U);
        mock_put(chunk, &pos, mock_start_code, sizeof(mock_start_code), 1U);
        mock_put(chunk, &pos, mock_header(type), 3U, 1U);
    } else {
        /* The start code (and maybe the header) of this slice ended the previous chunk. */
        if (mock.ideal_len + 7U <= MOCK_STREAM_MAX) {
            memcpy(mock.ideal + mock.ideal_len, mock_start_code, 4U);
            memcpy(mock.ideal + mock.ideal_len + 4U, mock_header(type), 3U);
            mock.ideal_len += 7U;
        }
        if (mock.next_has_header != 0U) {
            mock_put(chunk, &pos, mock_header(type), 3U, 0U);
        }
    }
    /* Payload (never 0x00 or 0x01) and the RBSP stop byte. Intact boundary: the next start code starts on a
     * word; broken boundary: one byte into a word, so the 01 lands in the next, uncounted word. */
    length = MOCK_PAYLOAD_BASE + (k % 7U) * 5U;
    residue = (final != 0U) ? 0U : (((mock.broken_mask >> (k % 32U)) & 1U) != 0U) ? 1U : 0U;
    while (((pos + length + 1U) % 4U) != residue) {
        length++;
    }
    for (i = 0U; i < length; ++i) {
        payload[i] = (uint8_t)(0x11U + ((i * 13U + k * 7U) % 0xE0U));
    }
    payload[length] = 0x80U;
    mock_put(chunk, &pos, payload, length + 1U, 1U);

    if (final != 0U) {
        static const uint8_t zeros[4] = {0U, 0U, 0U, 0U};
        mock_put(chunk, &pos, mock_eos, sizeof(mock_eos), 1U);
        mock_put(chunk, &pos, zeros, (4U - pos % 4U) % 4U, 1U);
    } else if (residue == 1U) {
        /* Broken (WA1): counted data ends in 00 00 00, "01 hh hh hh" is written but not counted. */
        mock_put(chunk, &pos, mock_start_code, 3U, 0U);
        chunk[pos] = 0x01U;
        memcpy(chunk + pos + 1U, mock_header(mock_type(k + 1U)), 3U);
        mock.next_has_header = 0U;
    } else {
        mock_put(chunk, &pos, mock_start_code, 4U, 0U);
        mock.next_has_header = 1U;
    }
    mock.last_chunk_bytes = pos;
    mock.regs[H264ENC_REG_STM_LEN / 4U] = pos / 4U;
}

static uint32_t mock_reg_rd(void *ctx, uint32_t off) {
    uint32_t s = mock.fmcnt & 0xFFFFU;
    (void)ctx;

    switch (off) {
    case H264ENC_REG_STAT:
        if (mock.active != 0U) {
            if (mock.error_pending != 0U) {
                return s | H264ENC_STAT_BUSY | H264ENC_STAT_ERROR;
            }
            if (mock.hang != 0U || --mock.polls_left > 0U) {
                return s | H264ENC_STAT_BUSY;
            }
            mock.active = 0U;
            if ((int32_t)mock.activations - 1 == mock.perf_miss_at) {
                mock.perf_missed++;
            }
            mock.fmcnt++;
            mock.seq_index++;
            return (mock.fmcnt & 0xFFFFU) | H264ENC_STAT_NORMAL | H264ENC_STAT_BUSY; /* busy until disabled */
        }
        if (mock.busy_left > 0U) {
            mock.busy_left--;
            return s | H264ENC_STAT_BUSY | H264ENC_STAT_NORMAL;
        }
        return s | ((mock.fmcnt > 1U) ? H264ENC_STAT_NORMAL : 0U);
    case H264ENC_REG_PERF_STATUS:
        return H264ENC_PERF_VALID | (((mock.fmcnt - 1U - mock.perf_missed) & 0xFFFFU) << 16);
    case H264ENC_REG_PERF_CYCLES:
        return 100000U + mock.fmcnt;
    case H264ENC_REG_PERF_MEM_WAIT:
        return 1000U;
    case H264ENC_REG_PERF_RD_BYTES:
        return 57024U;
    case H264ENC_REG_PERF_WR_BYTES:
        return mock.last_chunk_bytes;
    default:
        return mock.regs[(off / 4U) & 15U];
    }
}

static void mock_reg_wr(void *ctx, uint32_t off, uint32_t value) {
    (void)ctx;
    mock.regs[(off / 4U) & 15U] = value;
    if (off == H264ENC_REG_PERF_STATUS) {
        mock.perf_missed = 0U; /* clears the ordinal */
    }
    if (off != H264ENC_REG_SCON) {
        return;
    }
    if ((value & H264ENC_SCON_SRST) != 0U) {
        mock.fmcnt = 1U;
        mock.active = 0U;
        mock.busy_left = 0U;
        mock.seq_index = 0U;
        mock.next_has_header = 0U;
        mock.srst_count++;
    } else if ((value & H264ENC_SCON_ECE) != 0U) {
        if (mock.activations < MOCK_LOG_MAX) {
            mock.cmb_log[mock.activations] = mock.regs[H264ENC_REG_CMB / 4U];
        }
        mock.error_pending = ((int32_t)mock.activations == mock.error_at) ? 1U : 0U;
        mock.hang = ((int32_t)mock.activations == mock.hang_at) ? 1U : 0U;
        mock.activations++;
        mock.active = 1U;
        if ((value & H264ENC_SCON_STOP) != 0U) {
            mock.stop_count++;
        }
        mock.polls_left = MOCK_COMPLETE_POLLS;
        if (mock.error_pending == 0U && mock.hang == 0U) {
            mock_write_chunk(value & H264ENC_SCON_STOP);
        }
    } else if (mock.active != 0U) {
        mock.active = 0U; /* aborted activation */
        mock.error_pending = 0U;
        mock.hang = 0U;
    } else if (mock.fmcnt > 1U) {
        mock.busy_left = 1U;
    }
}

static uint64_t mock_now_us(void *ctx) {
    (void)ctx;
    return mock.now_us++;
}

static void mock_delay_us(void *ctx, uint32_t us) {
    const struct h264enc_hal_neon_fx1 *nf = (const struct h264enc_hal_neon_fx1 *)ctx;
    if (nf->yield != NULL) {
        nf->yield(nf->yield_ctx, us);
    }
    mock.now_us += (us != 0U) ? us : 1U;
}

static uint8_t *mock_range(const struct h264enc_hal_neon_fx1 *nf, uint32_t dma, uint32_t len) {
    const uint32_t cpu = dma + nf->dma_base;
    uint32_t i;
    for (i = 0U; i < nf->regions; ++i) {
        if (cpu >= nf->region[i].base && len <= nf->region[i].bytes && cpu - nf->region[i].base <= nf->region[i].bytes - len) {
            return (uint8_t *)(uintptr_t)cpu;
        }
    }
    return NULL;
}

static int mock_mem_wr(void *ctx, uint32_t dma, const void *src, uint32_t len) {
    uint8_t *p = mock_range((const struct h264enc_hal_neon_fx1 *)ctx, dma, len);
    if (p == NULL) {
        return -1;
    }
    memcpy(p, src, len);
    return 0;
}

static int mock_mem_rd(void *ctx, uint32_t dma, void *dst, uint32_t len) {
    uint8_t *p = mock_range((const struct h264enc_hal_neon_fx1 *)ctx, dma, len);
    if (p == NULL) {
        return -1;
    }
    memcpy(dst, p, len);
    return 0;
}

static int mock_mem_zero(void *ctx, uint32_t dma, uint32_t len) {
    uint8_t *p = mock_range((const struct h264enc_hal_neon_fx1 *)ctx, dma, len);
    if (p == NULL) {
        return -1;
    }
    memset(p, 0, len);
    mock.zero_calls++;
    mock.zero_addr = dma;
    mock.zero_bytes = len;
    return 0;
}

static void mock_barrier(void *ctx) {
    (void)ctx;
    mock.barrier_calls++;
}

int h264enc_hal_neon_fx1_init(struct h264enc_hal *hal, struct h264enc_hal_neon_fx1 *nf, uint32_t reg_base,
                              uint32_t dma_base) {
    if (hal == NULL || nf == NULL || reg_base == 0U) {
        return -1;
    }
    memset(nf, 0, sizeof(*nf));
    nf->reg_base = reg_base;
    nf->dma_base = dma_base;
    nf->tick_mhz = 1U;
    hal->ctx = nf;
    hal->reg_rd = mock_reg_rd;
    hal->reg_wr = mock_reg_wr;
    hal->now_us = mock_now_us;
    hal->delay_us = mock_delay_us;
    hal->irq_arm = NULL;
    hal->irq_wait = NULL;
    hal->mem_wr = mock_mem_wr;
    hal->mem_rd = mock_mem_rd;
    hal->mem_zero = mock_mem_zero;
    hal->barrier = mock_barrier;
    mock.init_calls++;
    mock.reg_base = reg_base;
    mock.dma_base = dma_base;
    return 0;
}

int h264enc_hal_neon_fx1_add_region(struct h264enc_hal_neon_fx1 *nf, uint32_t base, uint32_t bytes) {
    if (nf == NULL || bytes == 0U || nf->regions >= H264ENC_NEON_FX1_MAX_REGIONS) {
        return -1;
    }
    if ((base + bytes < base && base + bytes != 0U) || base < nf->dma_base) {
        return -1;
    }
    nf->region[nf->regions].base = base;
    nf->region[nf->regions].bytes = bytes;
    nf->regions++;
    return 0;
}

void h264enc_hal_neon_fx1_set_yield(struct h264enc_hal_neon_fx1 *nf, h264enc_neon_fx1_yield_fn yield,
                                    void *yield_ctx) {
    if (nf == NULL) {
        return;
    }
    nf->yield = yield;
    nf->yield_ctx = yield_ctx;
}

/* The mock completes by polling; the test does not configure an interrupt. */
int h264enc_hal_neon_fx1_set_irq(struct h264enc_hal *hal, struct h264enc_hal_neon_fx1 *nf,
                                 h264enc_neon_fx1_irq_arm_fn arm, h264enc_neon_fx1_irq_wait_fn wait, void *irq_ctx) {
    if (hal == NULL || nf == NULL || (arm == NULL) != (wait == NULL)) {
        return -1;
    }
    nf->irq_arm = arm;
    nf->irq_wait = wait;
    nf->irq_ctx = irq_ctx;
    return 0;
}
