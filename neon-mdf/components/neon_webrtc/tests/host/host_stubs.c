/* Host stubs for the libpeer pieces neon_webrtc does not build (SCTP data channels, mDNS). */
#include <stddef.h>
#include <stdint.h>
#include "address.h"
#include "sctp.h"
int sctp_create_association(Sctp *s, DtlsSrtp *d) { (void)s; (void)d; return -1; }
void sctp_destroy_association(Sctp *s) { (void)s; }
int sctp_is_connected(Sctp *s) { (void)s; return 0; }
void sctp_incoming_data(Sctp *s, char *b, size_t l) { (void)s; (void)b; (void)l; }
int sctp_outgoing_data(Sctp *s, char *b, size_t l, SctpDataPpid p, uint16_t i) { (void)s; (void)b; (void)l; (void)p; (void)i; return -1; }
void sctp_onmessage(Sctp *s, void (*f)(char *, size_t, void *, uint16_t)) { (void)s; (void)f; }
void sctp_onopen(Sctp *s, void (*f)(void *)) { (void)s; (void)f; }
void sctp_onclose(Sctp *s, void (*f)(void *)) { (void)s; (void)f; }
int mdns_resolve_addr(const char *h, Address *a) { (void)h; (void)a; return 0; }
