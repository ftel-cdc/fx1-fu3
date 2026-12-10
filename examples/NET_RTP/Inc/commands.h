#ifndef NET_RTP_COMMANDS_H
#define NET_RTP_COMMANDS_H
// ---------------------------------------------------------------------------
// NET_RTP: command handlers
// One handler per UART command; payload p[len] is the packet payload in rx_buf.
// ---------------------------------------------------------------------------

#include <stdint.h>

extern uint32_t stream_host_stop;   // 1: the last STREAM ended on a host byte
void cmd_ping(void);
void cmd_info(void);
void cmd_baud(const uint8_t *p, uint32_t len);
void cmd_write_stream(uint32_t len, uint32_t *sum);
void cmd_read(const uint8_t *p, uint32_t len);
void cmd_memtest(const uint8_t *p, uint32_t len);
void cmd_boot(const uint8_t *p, uint32_t len);
#ifdef NET_RTP_CAM
extern uint32_t app_exit_requested;
void cmd_exit(void);
#endif
void cmd_cfg(const uint8_t *p, uint32_t len);
void cmd_pattern(void);
uint32_t store_table(uint32_t frame);
void cmd_start(void);
void cmd_dump(const uint8_t *p, uint32_t len);
void cmd_eth_init(const uint8_t *p, uint32_t len);
void cmd_eth_cfg(const uint8_t *p, uint32_t len);
void cmd_eth_status(void);
void cmd_eth_test(const uint8_t *p, uint32_t len);
void cmd_stream(const uint8_t *p, uint32_t len);
#ifdef FX1_APP_AUTOSTREAM
void autostream(void);
#endif

#endif
