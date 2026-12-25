/* Host test of the CH2 slot hand-off of cam_isp.c (rgb_service, cam_rgb_take, cam_rgb_give: the lines between the
 * markers of run_host_test.sh, unchanged) and of fx1_isp_ch2_done/frame/free (fx1_isp_backend.c, whole) against a model
 * of the ISP's documented CH2 behaviour (fx1_isp_csr_ext.h): a frame takes the ring slot or the lowest free one, is
 * skipped when none is free, completes later with its frame ID; DONE is W1C, FREE is W1S. Random schedules of frames,
 * polls and a slow consumer. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fx1_isp/fx1_isp_csr.h"
#include "isp/platform/fx1/fx1_isp_backend.h"

#define R(n) FX1_ISP_##n##_OFFSET
#define CONFIG_CAM_STREAM_RGB 1
#define CAM_NO_SLOT 0xFFFFFFFFUL
#define CAM_RGB_SLOTS 4U
#define CAM_RGB_STRIDE 1920U
#define taskENTER_CRITICAL() (void)0
#define taskEXIT_CRITICAL() (void)0

typedef struct {
    uint32_t unused;
} cam_rgb_config_t;
static struct {
    fx1_isp_backend_t backend;
} work;
static uint32_t fault;
static bool started = true, returning;

/* ---- ISP model ---- */
static uint32_t done, free_slots, frame_of[4], ring, skipped, written;
static int writing = -1;
static uint32_t next_frame = 1000u;
static uint32_t held_by_test; /* slots the consumer reads: the model must never write them */

static uint32_t model_read(void *user, uint32_t offset) {
    (void)user;
    if (offset == R(CH2_ODMA_BUF_DONE)) {
        return done;
    }
    if (offset == R(CH2_ODMA_BUF_FREE)) {
        return free_slots;
    }
    for (unsigned i = 0; i < 4u; ++i) {
        if (offset == R(TUNE_CH2_BUF0_FRAME) + 4u * i) {
            assert((done & (1u << i)) != 0u); /* metadata only of completed slots */
            return frame_of[i];
        }
    }
    assert(!"unexpected register");
    return 0u;
}

static void model_write(void *user, uint32_t offset, uint32_t value) {
    (void)user;
    if (offset == R(CH2_ODMA_BUF_DONE)) {
        done &= ~value;
    } else if (offset == R(CH2_ODMA_BUF_FREE)) {
        assert((done & value) == 0u);                              /* DONE cleared first */
        assert((free_slots & value) == 0u);                        /* never given twice */
        assert(writing < 0 || (value & (1u << writing)) == 0u);    /* never while the ISP writes it */
        assert((value & held_by_test) == 0u);                      /* never while the consumer reads it */
        free_slots |= value;
    } else {
        assert(!"unexpected register");
    }
}

static void model_barrier(void *user) {
    (void)user;
}

static void model_start_frame(void) {
    const uint32_t frame = next_frame++;
    assert(writing < 0);
    if (free_slots == 0u) {
        ++skipped;
        return;
    }
    const uint32_t slot = (free_slots & (1u << ring)) != 0u ? ring : (uint32_t)__builtin_ctz(free_slots);
    free_slots &= ~(1u << slot);
    assert((held_by_test & (1u << slot)) == 0u);
    writing = (int)slot;
    frame_of[slot] = frame;
    ring = (slot + 1u) % 4u;
}

static void model_end_frame(void) {
    if (writing >= 0) {
        done |= 1u << writing;
        writing = -1;
        ++written;
    }
}

#include "rgb_block.h"

static uint32_t newest_done(uint32_t without) {
    uint32_t best = 0u;
    for (unsigned i = 0; i < 4u; ++i) {
        if ((done & ~without & (1u << i)) != 0u && frame_of[i] > best) {
            best = frame_of[i];
        }
    }
    return best;
}

int main(void) {
    fx1_isp_backend_t *const b = &work.backend;
    b->port.io.read = model_read;
    b->port.io.write = model_write;
    b->port.io.barrier = model_barrier;
    uint32_t taken = 0u;
    uint32_t slot = 0u;
    uint32_t frame = 0u;
    uint32_t longest_hold = 0u;

    rgb_enabled = true; /* before the outputs are armed: nothing is read or written */
    assert(!cam_rgb_take(&slot, &frame));
    b->ch2_stream.enabled = true;
    b->outputs_armed = true;
    free_slots = 15u;
    assert(!cam_rgb_take(&slot, &frame));

    srand(1);
    for (uint32_t run = 0u; run < 2000u; ++run) {
        uint32_t last = 0u;
        int hold = 0;
        int have = 0;
        const int slowness = 1 + rand() % 40; /* frames per inference */
        for (uint32_t step = 0u; step < 300u; ++step) {
            model_start_frame();
            if (rand() % 4 != 0) { /* the owner's poll, sometimes late */
                rgb_service();
            }
            model_end_frame();
            if (have && --hold <= 0) {
                held_by_test = 0u;
                cam_rgb_give(slot);
                assert((free_slots & (1u << slot)) != 0u);
                have = 0;
            }
            if (!have) {
                const uint32_t want = newest_done(0u);
                have = cam_rgb_take(&slot, &frame);
                assert(have == (want != 0u));
                if (have) {
                    assert(frame == want && frame == frame_of[slot] && frame > last);
                    last = frame;
                    held_by_test = 1u << slot;
                    hold = slowness;
                    ++taken;
                    longest_hold = (uint32_t)slowness > longest_hold ? (uint32_t)slowness : longest_hold;
                }
            }
            rgb_service();
            /* No slot is lost: free, being written, completed (held, ready). At most one waits, so two stay in turn. */
            const uint32_t writing_mask = writing >= 0 ? 1u << writing : 0u;
            assert((free_slots | done | writing_mask) == 15u && (free_slots & done) == 0u);
            assert(__builtin_popcount(done) <= 2);
        }
        if (have) {
            held_by_test = 0u;
            cam_rgb_give(slot);
            cam_rgb_give(slot); /* a second one is ignored */
        }
        next_frame += 5u;
    }
    assert(skipped == 0u); /* the owner polls every frame: a held slot leaves enough for the ISP */

    fault = 1u; /* a faulted or stopping owner hands nothing out and touches nothing */
    assert(!cam_rgb_take(&slot, &frame));
    fault = 0u;
    model_start_frame();
    model_end_frame();
    assert(cam_rgb_take(&slot, &frame));
    b->stopping = true;
    const uint32_t before = free_slots;
    cam_rgb_give(slot);
    assert(free_slots == before);
    cam_rgb_give(7u);
    printf("PASS CH2 slots: %u frames written, %u taken, consumer up to %u frames slow\n", written, taken, longest_hold);
    return 0;
}
