#ifndef RTP_RAW_RTP_RAW_H
#define RTP_RAW_RTP_RAW_H
// ---------------------------------------------------------------------------
// RTP_RAW_STREAM: uncompressed video over RTP, RFC 4175 (sampling=RGB, depth 8)
//
// Each packet carries one segment of one line, read by the MAC DMA straight
// from the frame buffer in DDR (zero copy):
//   RTP header (12)  V=2, M = last packet of the frame, PT, seq[15:0],
//                    timestamp (90 kHz), SSRC
//   ext seq (2)      seq[31:16]
//   line header (6)  length (bytes), F=0 | line number, C=0 | pixel offset
//   payload          3 * pixels bytes, R G B per pixel as stored by the ISP
// GStreamer: rtpvrawdepay with
//   caps "application/x-rtp, media=(string)video, clock-rate=(int)90000,
//         encoding-name=(string)RAW, sampling=(string)RGB, depth=(string)8,
//         width=(string)640, height=(string)360, payload=(int)96"
// ---------------------------------------------------------------------------

#include <stdint.h>

#define RTP_RAW_PT    96u
#define RTP_RAW_HEAD  20u          /* RTP + extended sequence + one line header */

typedef struct {
    uint32_t width, height, stride;    /* pixels, lines, bytes between lines in DDR */
    uint32_t px_per_pkt;               /* pixels per packet, 3 * px_per_pkt + 62 <= 1514 */
    uint32_t sport, pt, ssrc;
    uint32_t seq;                      /* 32-bit extended sequence number of the next packet */
    uint32_t pkts, bytes, errors, last_err;
} rtp_raw_t;

void rtp_raw_init(rtp_raw_t *r, uint32_t width, uint32_t height, uint32_t stride, uint32_t px_per_pkt,
                  uint32_t sport);
/* One frame at DDR address base, 90 kHz timestamp ts90. between(k) is called
 * after packet k (k = 0, 1, ...) of the frame, e.g. to service the ISP and
 * the receive side. Returns 0, or FX1_ETH_E_NO_DEST / FX1_ETH_E_NOT_UP
 * (frame abandoned). Other send errors are counted and the frame goes on. */
uint32_t rtp_raw_send_frame(rtp_raw_t *r, uint32_t base, uint32_t ts90, void (*between)(uint32_t k));

#endif
