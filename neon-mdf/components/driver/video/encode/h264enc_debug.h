/*
 * h264enc_debug.h - checks and diagnostics for the H.264 encoder driver.
 *
 * Nothing here is needed to encode; it explains what happened. Build with
 * -DH264ENC_DEBUG=0 to compile it out: the functions become empty inline
 * stubs (h264enc_strerror returns a generic text), h264enc_debug.c compiles to
 * nothing, and callers need no #ifdefs.
 *
 * No printf dependency: text goes to a caller print callback, one line per
 * call, without a trailing newline. A small formatter (h264enc_dbg_snprintf)
 * is provided for freestanding builds: %s %c %d %u %x %X %%, width, '0' and
 * '-' flags. Integer conversions take 32-bit arguments (uint32_t, int32_t,
 * int, unsigned); the 'll' modifier takes 64-bit ones. (Not printf: no
 * 'l', no floating point; uint32_t is 'unsigned long' with newlib.)
 */
#ifndef H264ENC_DEBUG_H
#define H264ENC_DEBUG_H

#include <stdint.h>

#include "h264enc.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef H264ENC_DEBUG
#define H264ENC_DEBUG 1
#endif

/* One line of text (no newline). */
typedef void (*h264enc_print_fn)(void *ctx, const char *line);

/* Result of h264enc_dbg_scan_nal(). */
#define H264ENC_DBG_MAX_OFFS 8u
struct h264enc_nal_report {
    uint32_t bytes;             /* bytes scanned */
    uint32_t nal_units;         /* start codes (3- or 4-byte) */
    uint32_t type_count[32];    /* NAL units by nal_unit_type (7 SPS, 8 PPS, 5 IDR, 1 slice, 11 EOS) */
    uint32_t slices_i, slices_p, slices_b, slices_other;
    uint32_t missing;           /* zero runs >= 3 bytes not followed by 00/01: a start code was
                                   zeroed (WA1 signature in a raw stream) */
    uint32_t missing_off[H264ENC_DBG_MAX_OFFS];   /* offsets of the first ones */
    uint32_t forbidden;         /* 00 00 02 sequences (never valid in Annex-B) */
    uint32_t leading;           /* bytes before the first start code */
    uint32_t first_type, last_type;   /* nal_unit_type of the first/last unit, 0xFF = none */
};

#if H264ENC_DEBUG

/* ---- Text --------------------------------------------------------------- */
const char *h264enc_strerror(int err);
const char *h264enc_cfg_reason_str(int reason);   /* enum h264enc_cfg_reason */
const char *h264enc_state_str(uint32_t state);    /* enum h264enc_state */

/* Formatter (subset of snprintf); always NUL-terminates; returns the length
 * written (truncated to cap - 1). */
int h264enc_dbg_snprintf(char *buf, uint32_t cap, const char *fmt, ...);
/* Formats one line (up to 191 characters) and passes it to fn. */
void h264enc_dbg_printf(h264enc_print_fn fn, void *pctx, const char *fmt, ...);

/* ---- Register decoding -------------------------------------------------- */
/* "BUSY NORMAL ERROR fmcnt=N" etc. into buf; return buf. */
const char *h264enc_dbg_decode_stat(uint32_t stat, char *buf, uint32_t cap);
const char *h264enc_dbg_decode_scon(uint32_t scon, char *buf, uint32_t cap);
const char *h264enc_dbg_decode_perf(uint32_t perf_status, char *buf, uint32_t cap);
const char *h264enc_dbg_decode_reg(uint32_t off, uint32_t value, char *buf, uint32_t cap);
const char *h264enc_dbg_reg_name(uint32_t off);

/* Reads and prints all 16 registers (decoded). Reading STAT/STM_LEN clears
 * the interrupt line, as on any read. */
void h264enc_dbg_dump_regs(const struct h264enc_ctx *ctx, h264enc_print_fn fn, void *pctx);

/* ---- Configuration ------------------------------------------------------ */
/* Same verdict as h264enc_config() (also the HAL IRQ check when ctx is not
 * NULL), with the reason as text in why. Returns H264ENC_OK or
 * H264ENC_ERR_CFG. */
int h264enc_dbg_check_cfg(const struct h264enc_ctx *ctx, const struct h264enc_cfg *cfg, char *why,
                          uint32_t cap);
/* Prints the configuration, the derived buffer sizes and advisory notes
 * (B frames need future source frames; timeout vs expected frame time). */
void h264enc_dbg_print_cfg(const struct h264enc_cfg *cfg, h264enc_print_fn fn, void *pctx);

/* ---- Results ------------------------------------------------------------ */
/* One line: index, type, bytes, cycles, cycles/MB, mem wait %, bytes. */
void h264enc_dbg_print_stats(const struct h264enc_cfg *cfg, const struct h264enc_frame_stats *st,
                             h264enc_print_fn fn, void *pctx);

/* ---- NAL stream --------------------------------------------------------- */
/* Scans an Annex-B byte stream (one chunk or a whole stream). */
void h264enc_dbg_scan_nal(const uint8_t *data, uint32_t len, struct h264enc_nal_report *r);
void h264enc_dbg_print_nal_report(const struct h264enc_nal_report *r, h264enc_print_fn fn, void *pctx);

/* Classifies the boundary between two consecutive chunks:
 *   0 = ok, start code inside the window;
 *   1 = ok, previous chunk ends with the full word 00 00 00 01 (slice data
 *       ended on a word boundary; the header starts the next chunk);
 *   2 = BROKEN: previous chunk ends in zeros, no start code (WA1);
 *   3 = BROKEN otherwise (no start code, no zero tail: WA1 cannot repair).
 * Writes a one-line description with the tail/head bytes into buf. */
int h264enc_dbg_boundary(const uint8_t *prev, uint32_t plen, const uint8_t *next, uint32_t nlen,
                         char *buf, uint32_t cap);

/* WA1 diagnosis: reads the word right after the counted data
 * (nal_addr + nal_bytes) through hal->mem_rd. In a broken activation it is
 * usually the uncounted "01 hh hh hh" (hh = I/P/B header). Returns 1 if it
 * is 01 + a known header, 0 if not, < 0 if it cannot be read. *word gets
 * the bytes as a little-endian word. Diagnosis only (not reliable for the
 * repair: 2 of 41 broken boundaries on the board had something else). */
int h264enc_dbg_nal_lastword(const struct h264enc_hal *hal, uint32_t nal_addr, uint32_t nal_bytes,
                             uint32_t *word);

/* WA3 diagnosis: fill [addr, addr + len) with a 32-bit marker before an
 * activation (hal->mem_wr), then measure how far the encoder wrote past
 * the counted end (end_addr = nal_addr + nal_bytes) inside `window` bytes.
 * *overrun = bytes from end_addr to the end of the last word that is not
 * the marker (0 = untouched). Returns 0, 1 if the last word of the window
 * was overwritten too (the overrun may go further), < 0 on access errors. */
int h264enc_dbg_nal_prefill(const struct h264enc_hal *hal, uint32_t addr, uint32_t len, uint32_t marker);
int h264enc_dbg_nal_overrun(const struct h264enc_hal *hal, uint32_t end_addr, uint32_t window,
                            uint32_t marker, uint32_t *overrun);

#else /* !H264ENC_DEBUG: empty stubs */

static inline const char *h264enc_strerror(int err) { (void)err; return "h264enc error"; }
static inline const char *h264enc_cfg_reason_str(int reason) { (void)reason; return ""; }
static inline const char *h264enc_state_str(uint32_t state) { (void)state; return ""; }
static inline int h264enc_dbg_snprintf(char *buf, uint32_t cap, const char *fmt, ...)
{ (void)fmt; if (buf && cap) buf[0] = 0; return 0; }
static inline void h264enc_dbg_printf(h264enc_print_fn fn, void *pctx, const char *fmt, ...)
{ (void)fn; (void)pctx; (void)fmt; }
static inline const char *h264enc_dbg_decode_stat(uint32_t v, char *buf, uint32_t cap)
{ (void)v; if (buf && cap) buf[0] = 0; return buf; }
static inline const char *h264enc_dbg_decode_scon(uint32_t v, char *buf, uint32_t cap)
{ (void)v; if (buf && cap) buf[0] = 0; return buf; }
static inline const char *h264enc_dbg_decode_perf(uint32_t v, char *buf, uint32_t cap)
{ (void)v; if (buf && cap) buf[0] = 0; return buf; }
static inline const char *h264enc_dbg_decode_reg(uint32_t off, uint32_t v, char *buf, uint32_t cap)
{ (void)off; (void)v; if (buf && cap) buf[0] = 0; return buf; }
static inline const char *h264enc_dbg_reg_name(uint32_t off) { (void)off; return ""; }
static inline void h264enc_dbg_dump_regs(const struct h264enc_ctx *ctx, h264enc_print_fn fn, void *pctx)
{ (void)ctx; (void)fn; (void)pctx; }
static inline int h264enc_dbg_check_cfg(const struct h264enc_ctx *ctx, const struct h264enc_cfg *cfg,
                                        char *why, uint32_t cap)
{
    if (why && cap) why[0] = 0;
    if (h264enc_cfg_check(cfg) != H264ENC_CFG_OK) return H264ENC_ERR_CFG;
    if (ctx && cfg->use_irq && (!ctx->hal || !ctx->hal->irq_arm || !ctx->hal->irq_wait)) return H264ENC_ERR_CFG;
    return H264ENC_OK;
}
static inline void h264enc_dbg_print_cfg(const struct h264enc_cfg *cfg, h264enc_print_fn fn, void *pctx)
{ (void)cfg; (void)fn; (void)pctx; }
static inline void h264enc_dbg_print_stats(const struct h264enc_cfg *cfg, const struct h264enc_frame_stats *st,
                                           h264enc_print_fn fn, void *pctx)
{ (void)cfg; (void)st; (void)fn; (void)pctx; }
static inline void h264enc_dbg_scan_nal(const uint8_t *data, uint32_t len, struct h264enc_nal_report *r)
{ (void)data; (void)len; (void)r; }
static inline void h264enc_dbg_print_nal_report(const struct h264enc_nal_report *r, h264enc_print_fn fn, void *pctx)
{ (void)r; (void)fn; (void)pctx; }
static inline int h264enc_dbg_boundary(const uint8_t *prev, uint32_t plen, const uint8_t *next, uint32_t nlen,
                                       char *buf, uint32_t cap)
{ (void)prev; (void)plen; (void)next; (void)nlen; if (buf && cap) buf[0] = 0; return 0; }
static inline int h264enc_dbg_nal_lastword(const struct h264enc_hal *hal, uint32_t a, uint32_t n, uint32_t *w)
{ (void)hal; (void)a; (void)n; if (w) *w = 0; return 0; }
static inline int h264enc_dbg_nal_prefill(const struct h264enc_hal *hal, uint32_t a, uint32_t n, uint32_t m)
{ (void)hal; (void)a; (void)n; (void)m; return 0; }
static inline int h264enc_dbg_nal_overrun(const struct h264enc_hal *hal, uint32_t a, uint32_t w, uint32_t m,
                                          uint32_t *o)
{ (void)hal; (void)a; (void)w; (void)m; if (o) *o = 0; return 0; }

#endif /* H264ENC_DEBUG */

#ifdef __cplusplus
}
#endif

#endif /* H264ENC_DEBUG_H */
