/* Host stand-in for the zero-copy part of neon_eth.h (same names and semantics). */
#ifndef NEON_ETH_H
#define NEON_ETH_H
#include <stdint.h>
#include "neon_types.h"
#define NEON_ETH_TX_REF_SEGMENTS_MAX 4U
typedef struct neon_eth_handle_s neon_eth_handle_t;
typedef struct neon_eth_segment_s {
    const uint8_t *data;
    uint32_t size_bytes;
} neon_eth_segment_t;
neon_status_t neon_eth_transmit_ref(neon_eth_handle_t *handle, const neon_eth_segment_t *segments, uint32_t count,
                                    uint32_t *ticket);
neon_status_t neon_eth_get_tx_retired(neon_eth_handle_t *handle, uint32_t *retired);
static inline int neon_eth_tx_ticket_done(uint32_t retired, uint32_t ticket) {
    return (int32_t)(retired - ticket) >= 0;
}
#endif
