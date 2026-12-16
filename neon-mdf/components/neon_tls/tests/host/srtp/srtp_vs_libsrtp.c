/* Host cross-check: neon_tls_srtp (mbedTLS software GCM) against libsrtp (OpenSSL), AEAD_AES_128_GCM.
 * RTP with CSRCs and header extensions across a sequence-number wrap (ROC), tamper detection, SRTCP, decryption in
 * both directions. Built and run by run_host_test.sh (2026-12-16: 141 checks, 0 failures). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "srtp.h"
#include "neon_tls_srtp.h"

static unsigned rng = 12345;
static unsigned char rb(void) { rng = rng * 1103515245u + 12345u; return (unsigned char)(rng >> 16); }

static int make_rtp(unsigned char *p, unsigned seq, unsigned ssrc, int cc, int ext, int payload) {
    int n = 0;
    p[n++] = 0x80 | (ext ? 0x10 : 0) | cc; p[n++] = 96;
    p[n++] = seq >> 8; p[n++] = seq;
    p[n++] = 0x12; p[n++] = 0x34; p[n++] = 0x56; p[n++] = 0x78;
    p[n++] = ssrc >> 24; p[n++] = ssrc >> 16; p[n++] = ssrc >> 8; p[n++] = ssrc;
    for (int i = 0; i < cc * 4; ++i) p[n++] = rb();
    if (ext) { p[n++] = 0xBE; p[n++] = 0xDE; p[n++] = 0; p[n++] = 2; for (int i = 0; i < 8; ++i) p[n++] = rb(); }
    for (int i = 0; i < payload; ++i) p[n++] = rb();
    return n;
}

static srtp_t mk(const unsigned char *key, const unsigned char *salt, int outbound) {
    srtp_policy_t pol; srtp_t s;
    srtp_policy_create(&pol);
    srtp_ssrc_t ssrc = { outbound ? ssrc_any_outbound : ssrc_any_inbound, 0 };
    srtp_policy_set_ssrc(pol, ssrc);
    if (srtp_policy_set_profile(pol, srtp_profile_aead_aes_128_gcm) != srtp_err_status_ok) { puts("profile"); exit(1); }
    if (srtp_policy_add_key(pol, key, 16, salt, 12, NULL, 0) != srtp_err_status_ok) { puts("key"); exit(1); }
    if (srtp_create(&s, pol) != srtp_err_status_ok) { puts("create"); exit(1); }
    srtp_policy_destroy(pol);
    return s;
}

int main(void) {
    unsigned char key[16], salt[12];
    int fails = 0, checks = 0;
    srtp_init();
    for (int i = 0; i < 16; ++i) key[i] = rb();
    for (int i = 0; i < 12; ++i) salt[i] = rb();
    srtp_t ref_out = mk(key, salt, 1), ref_in = mk(key, salt, 0);
    neon_tls_srtp_t out, in;
    if (neon_tls_srtp_init(&out, NEON_TLS_SRTP_PROFILE_AEAD_AES_128_GCM, key, salt) ||
        neon_tls_srtp_init(&in, NEON_TLS_SRTP_PROFILE_AEAD_AES_128_GCM, key, salt)) { puts("init"); return 1; }
    unsigned seq = 65530;
    for (int k = 0; k < 40; ++k, seq = (seq + 1) & 0xFFFF) {
        unsigned char rtp[1600], a[1700], b[1700], c[1700];
        int len = make_rtp(rtp, seq, 0x11223344u, k % 3, k % 2, (k * 37) % 1200);
        size_t alen = sizeof(a), blen = len;
        if (srtp_protect(ref_out, rtp, len, a, &alen, 0) != srtp_err_status_ok) { puts("ref protect"); return 1; }
        memcpy(b, rtp, len);
        int r = neon_tls_srtp_protect(&out, b, &blen, sizeof(b));
        ++checks;
        if (r || blen != alen || memcmp(a, b, alen)) { printf("RTP mismatch seq %u r %d len %zu/%zu\n", seq, r, blen, alen); ++fails; }
        /* neon unprotect of libsrtp output, libsrtp unprotect of neon output */
        size_t clen = alen; memcpy(c, a, alen);
        ++checks;
        if (neon_tls_srtp_unprotect(&in, c, &clen) || clen != (size_t)len || memcmp(c, rtp, len)) { printf("neon unprotect seq %u\n", seq); ++fails; }
        unsigned char d[1700]; size_t dlen = sizeof(d);
        ++checks;
        if (srtp_unprotect(ref_in, b, blen, d, &dlen) != srtp_err_status_ok || dlen != (size_t)len || memcmp(d, rtp, len)) { printf("ref unprotect seq %u\n", seq); ++fails; }
    }
    /* tamper */
    {
        unsigned char rtp[200], b[300]; int len = make_rtp(rtp, seq, 0x11223344u, 0, 0, 100);
        size_t blen = len; memcpy(b, rtp, len); neon_tls_srtp_protect(&out, b, &blen, sizeof(b));
        b[20] ^= 1; ++checks;
        if (neon_tls_srtp_unprotect(&in, b, &blen) != NEON_TLS_SRTP_ERR_AUTH) { puts("tamper not detected"); ++fails; }
    }
    /* SRTCP */
    for (int k = 0; k < 10; ++k) {
        unsigned char rtcp[200], a[300], b[300], c[300];
        int len = 8 + 4 * (k + 1);
        rtcp[0] = 0x81; rtcp[1] = 201; rtcp[2] = 0; rtcp[3] = (len / 4) - 1;
        rtcp[4] = 0xAA; rtcp[5] = 0xBB; rtcp[6] = 0xCC; rtcp[7] = 0xDD;
        for (int i = 8; i < len; ++i) rtcp[i] = rb();
        size_t alen = sizeof(a), blen = len;
        if (srtp_protect_rtcp(ref_out, rtcp, len, a, &alen, 0) != srtp_err_status_ok) { puts("ref rtcp"); return 1; }
        memcpy(b, rtcp, len);
        int r = neon_tls_srtp_protect_rtcp(&out, b, &blen, sizeof(b));
        ++checks;
        if (r || blen != alen || memcmp(a, b, alen)) { printf("RTCP mismatch %d r %d len %zu/%zu\n", k, r, blen, alen); ++fails; }
        size_t clen = alen; memcpy(c, a, alen); ++checks;
        if (neon_tls_srtp_unprotect_rtcp(&in, c, &clen) || clen != (size_t)len || memcmp(c, rtcp, len)) { printf("neon rtcp unprotect %d\n", k); ++fails; }
    }
    printf("checks %d failures %d\n", checks, fails);
    return fails != 0;
}
