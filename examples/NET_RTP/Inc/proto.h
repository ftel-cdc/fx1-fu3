#ifndef NET_RTP_PROTO_H
#define NET_RTP_PROTO_H
// ---------------------------------------------------------------------------
// NET_RTP: UART packet protocol
// Constants shared with tools/fx1_uart_test.py and tools/fx1_eth_stream_ctl.py.
// ---------------------------------------------------------------------------

#include <stdint.h>

#define APP_MAGIC        0x41315846u  // "FX1A"
#define APP_VERSION      1u

#define CMD_PING         0x01u
#define CMD_INFO         0x02u
#define CMD_BAUD         0x03u
#define CMD_CFG          0x04u
#define CMD_PATTERN      0x05u
#define CMD_START        0x06u
#define CMD_DUMP         0x07u
#define CMD_WRITE        0x10u
#define CMD_READ         0x11u
#define CMD_MEMTEST      0x12u
#define CMD_BOOT         0x13u   // fu3 platform only
#define CMD_EXIT         0x14u   // cam platform: return to the resident firmware (UART back to 115200)
#define CMD_CAM_INIT     0x20u   // FX1_APP_CAMERA images
#define CMD_CAM_STATUS   0x21u
#define CMD_CAM_WB       0x22u   // r, g, b gains (8.8 fixed point)
#define CMD_CAM_RAW      0x23u   // RAW Bayer bypass on/off
#define CMD_ETH_INIT     0x30u   // FX1_APP_ETH images
#define CMD_ETH_CFG      0x31u
#define CMD_STREAM       0x32u
#define CMD_ETH_STATUS   0x33u
#define CMD_ETH_TEST     0x34u
#define ETH_CFG_LOCK     1u     // ETH_CFG flags: fixed destination (plain UDP)

#define SRC_PATTERN      0u
#define SRC_LOADED       1u
#define SRC_CAMERA       2u
#define DELIVER_STREAM   0u
#define DELIVER_STORE    1u
#define CFG_FLAG_VERBOSE 1u   // one LOG line per frame
#define CFG_FLAG_NOPACE  2u   // ignore the frame rate, encode back to back
#define CFG_FLAG_ORDER   4u   // u16 display index per activation at STAGING_BASE
// NAL address per activation (STORE): default = each frame at a new 64-byte
// aligned address; CONTIG = right after the previous frame's STM_LEN bytes
// (word aligned, one continuous byte stream); KEEP = REG_NAL written once at
// the first frame, the encoder advances it itself.
#define CFG_FLAG_NAL_CONTIG 8u
#define CFG_FLAG_NAL_KEEP   16u
// cam platform, camera source: encode the writer's 1080-row I420 slot as it is,
// without moving the chroma planes to the coded height (camera_xv.c).
#define CFG_FLAG_CAM_NOFIX  32u
#define CFG_GOP_M(f)     (((f) >> 8) & 15u)   // 0 = 1 (I-only)
#define CFG_GOP_N(f)     (((f) >> 12) & 15u)  // 0 = 1
#define MAX_ORDER_FRAMES (STAGING_BYTES / 2u)

#define FRAME_FLAG_LATE  1u   // finished after its next frame's start time

#define ERR_BAD_CMD      0xdead0801u
#define ERR_BAD_LEN      0xdead0802u
#define ERR_BAD_SUM      0xdead0803u
#define ERR_BAD_ADDR     0xdead0804u
#define ERR_BAD_CFG      0xdead0805u
#define ERR_NOT_CFG      0xdead0806u
#define ERR_NO_STORE     0xdead0807u
#define ERR_RESET        0xdead0808u
#define ERR_STAT_ERROR   0xdead0809u
#define ERR_TIMEOUT      0xdead080au
#define ERR_BUSY_STUCK   0xdead080bu
#define ERR_NAL_LEN      0xdead080cu
#define ERR_STORE_FULL   0xdead080du
#define ERR_ABORTED      0xdead080eu
#define ERR_NO_CAMERA    0xdead080fu
#define ERR_MEMTEST      0xdead0810u
#define ERR_DDR_NOT_READY 0xdead0811u
#define ERR_CAM_I2C      0xdead0812u
#define ERR_CAM_CSI      0xdead0813u
#define ERR_CAM_NO_FRAME 0xdead0814u
#define ERR_CAM_NOT_INIT 0xdead0815u
#define ERR_CAM_OVERRUN  0xdead0816u
#define ERR_ETH_NOT_UP   0xdead0817u
#define ERR_ETH_TX       0xdead0818u

#define POLL_LIMIT       200000000u
#define RX_BUF_BYTES     256u

#ifndef FX1_UART_DIVISOR
#define FX1_UART_DIVISOR 54  // 100 MHz / (16 * 54) ~= 115740 baud
#endif


extern uint8_t rx_buf[RX_BUF_BYTES];
extern uint32_t cur_cmd;
extern uint32_t cur_seq;
uint32_t get_u32(const uint8_t *p);
uint32_t get_u16(const uint8_t *p);
void send_response(uint32_t status, const uint32_t *words, uint32_t count);
void send_memory_response(uint32_t addr, uint32_t bytes);
void send_frame(uint32_t frame, uint32_t nal_addr, uint32_t bytes, uint32_t enc_cycles, uint32_t t_start, uint32_t t_done, uint32_t flags);

#endif
