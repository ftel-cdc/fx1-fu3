/**
 * @file    neon_webrtc_sctp_stubs.c
 * @brief   libpeer's SCTP entry points when data channels are not built (CONFIG_NEON_MDF_WEBRTC_DATACHANNEL=n): the
 *          internal SCTP of libpeer (sctp.c) is left out to save code; a peer session asking for a data channel is
 *          refused by neon_webrtc_peer_create().
 */
#include <stddef.h>
#include <stdint.h>

#include "sctp.h"

int sctp_create_association(Sctp *sctp, DtlsSrtp *dtls_srtp) {
    (void)sctp, (void)dtls_srtp;
    return -1;
}

void sctp_destroy_association(Sctp *sctp) {
    (void)sctp;
}

int sctp_is_connected(Sctp *sctp) {
    (void)sctp;
    return 0;
}

void sctp_incoming_data(Sctp *sctp, char *buf, size_t len) {
    (void)sctp, (void)buf, (void)len;
}

int sctp_outgoing_data(Sctp *sctp, char *buf, size_t len, SctpDataPpid ppid, uint16_t sid) {
    (void)sctp, (void)buf, (void)len, (void)ppid, (void)sid;
    return -1;
}

void sctp_onmessage(Sctp *sctp, void (*onmessage)(char *msg, size_t len, void *userdata, uint16_t sid)) {
    (void)sctp, (void)onmessage;
}

void sctp_onopen(Sctp *sctp, void (*onopen)(void *userdata)) {
    (void)sctp, (void)onopen;
}

void sctp_onclose(Sctp *sctp, void (*onclose)(void *userdata)) {
    (void)sctp, (void)onclose;
}

void sctp_tick(Sctp *sctp) {
    (void)sctp;
}
