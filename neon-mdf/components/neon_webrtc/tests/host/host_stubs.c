/* Host stubs for the libpeer pieces neon_webrtc does not build (mDNS). */
#include <stddef.h>
#include <stdint.h>
#include "address.h"
int mdns_resolve_addr(const char *h, Address *a) { (void)h; (void)a; return 0; }
