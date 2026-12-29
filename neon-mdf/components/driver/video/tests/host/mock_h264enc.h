/**
 * @file mock_h264enc.h
 * @brief Mock encoder behind a host replacement of h264enc_hal_neon_fx1.c, for test_neon_video.c.
 * @details
 * The mock implements h264enc_hal_neon_fx1_init/add_region/set_yield with the same contract as the Neon FX1
 * HAL, but the register window is an array and DMA addresses are host addresses (the test maps its buffers
 * below 4 GiB). It models the register behaviour h264enc relies on: soft reset (STAT = 1), one activation
 * per SCON.ECE, completion after a few STAT polls (NORMAL, FMCNT + 1), BUSY once after disable, STM_LEN,
 * PERF snapshot with the frame ordinal. Each activation writes a synthetic Annex-B chunk (SPS/PPS first,
 * slice headers of the frame type, non-zero payload, end-of-stream NAL on STOP) and can reproduce the WA1
 * boundary bug: the next start code ends up one word after the counted data. ideal[] collects the stream a
 * bug-free encoder would have written, so a test can compare the WA1-repaired output with it.
 * The chunk content is made up for the test; it is not encoder output.
 */
#ifndef MOCK_H264ENC_H
#define MOCK_H264ENC_H

#include <stdint.h>

#define MOCK_STREAM_MAX (256U * 1024U)
#define MOCK_LOG_MAX 64U

typedef struct {
    /* Encoder model. */
    uint32_t regs[16];
    uint32_t fmcnt;           /* Frames done + 1. */
    uint32_t active;          /* An activation is running. */
    uint32_t polls_left;      /* STAT reads until it completes. */
    uint32_t busy_left;       /* STAT reads with BUSY after SCON = 0. */
    uint32_t error_pending;   /* This activation reports STAT.ERROR. */
    uint32_t hang;            /* This activation never completes. */
    uint32_t seq_index;       /* Activation index in the sequence (SRST resets it). */
    uint32_t activations;     /* Activations since mock_reset(). */
    uint32_t next_has_header; /* The next chunk starts with the 3 slice header bytes. */
    uint32_t last_chunk_bytes;
    uint32_t perf_missed;     /* Activations of this sequence missing in the PERF ordinal. */
    uint32_t cmb_log[MOCK_LOG_MAX]; /* CMB register of each activation. */
    uint32_t srst_count;
    uint32_t stop_count;      /* Activations with SCON.STOP (end of stream). */
    /* HAL bookkeeping. */
    uint32_t init_calls;
    uint32_t reg_base;
    uint32_t dma_base;
    uint64_t now_us;
    uint32_t barrier_calls;
    uint32_t zero_calls;
    uint32_t zero_addr;
    uint32_t zero_bytes;
    uint32_t dma_prepare_calls;
    uint32_t dma_complete_calls;
    /* Fault injection, set by the test after mock_reset(). */
    int32_t error_at;         /* Activation (since mock_reset) that sets STAT.ERROR; -1 none. */
    int32_t hang_at;          /* Activation that never completes; -1 none. */
    uint32_t broken_mask;     /* Bit k: the boundary after sequence activation k is broken (WA1). */
    int32_t perf_miss_at;     /* Activation that the PERF block does not count; -1 none. */
    /* Stream a bug-free encoder writes (all sequences since mock_reset). */
    uint8_t ideal[MOCK_STREAM_MAX];
    uint32_t ideal_len;
} mock_encoder_t;

extern mock_encoder_t mock;

void mock_reset(void);

#endif /* MOCK_H264ENC_H */
