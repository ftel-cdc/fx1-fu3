# FX1_CRYPTO_TEST

Tests of the crypto accelerators of the FX1 FPGA camera image **Profile 1**
(`/home/shared/fx1_fpga/runs/profile1_crypto_1512/m_fpt_fx1_camera_board_top.pdi`, fx1_v2_fpga `d5a3461`,
crypto at 100 MHz, ECDSA core at 50 MHz) through the Neon drivers:

| Driver | Header | Engine in the PDI | CSR / data / PLIC |
|---|---|---|---|
| `aes_gcm` | `aes_gcm/neon_aes_gcm.h` | VLSIT AES-GCM accelerator, AES-128-GCM only (wrapper), decrypt policy A | `0x08600000` / `0x08610000` / 3 |
| `chacha20` | `chacha20/neon_chacha20.h` | raw ChaCha20 block engine (`m_fpt_fx1_profile1_chacha20.sv`), no Poly1305 | `0x08620000` / - / 7 |
| `sha` | `sha/neon_sha.h` | VLSIT SHA2/SHA3 hash IP, SHA-256 only, 1 context, hardware padding | `0x08660000` / `0x08670000` / 9 |
| `ecdsa` | `ecdsa/neon_ecdsa.h` | VLSIT digital signature IP, ECDSA P-256 sign/verify, deterministic nonce | `0x08640000` / - / 8 |

Addresses and IRQs come from `fx1/fx1_platform_fpga_camera.h`; on another FX1 image `init` returns
`NEON_NOT_SUPPORTED`. Kconfig: `NEON_MDF_DRIVER_AES_GCM`, `_CHACHA20`, `_SHA`, `_ECDSA` (menu
"FX1 crypto accelerators", default n). Each header documents its API, limits and the engine rules the backend
keeps (whole-word CSR access, command acknowledgement, FIFO flow control, key wiping).

## Build and run

```sh
. scripts/env/env.sh                      # superproject: toolchain, NEON_MDF_PYTHON3
cd neon_mdf/examples/FX1_CRYPTO_TEST
cmake --preset FX1_FPGA_CAM
cmake --build build/FX1_FPGA_CAM
cmake --build build/FX1_FPGA_CAM --target run-fpga   # board shared: ask before loading
# PDI profile1_crypto_1712 on: same test with the image in the executable DDR4 (stage-2 loader)
cmake --preset FX1_FPGA_CAM_DDR && cmake --build build/FX1_FPGA_CAM_DDR --target run-fpga
```

`CONFIG_NEON_MDF_DRIVER_AES_GCM_DMA` (sdkconfig, y) adds the AES-GCM DMA group: the GCM test cases, random
lengths/alignments and authentication failures through the staging buffer with 1- and 16-word bursts, zero-copy
messages in the DMA window (`.aes_dma`, also in place) with guard bytes after outputs whose length is not a multiple of
4, the end-of-message interrupt with DMA, and the speed of every path. Turn it off for PDI `profile1_crypto_1512` (no
AES DMA controller: an access traps). The ECDSA input kind (Kconfig choice `NEON_MDF_DRIVER_ECDSA_INPUT`) is detected
by `neon_ecdsa_init()` by default (`_AUTO`: one known-answer signature, the log prints the kind and the init cycles);
`_DIGEST` / `_MESSAGE` fix it. The known answers below show which one the PDI implements either way.

One FreeRTOS task runs the groups in this order (AES-GCM last: it is the only engine whose data window can
stall the bus if the engine misbehaves) and returns the verdict to the monitor (`FX1 APP EXIT`, 0x5555 =
pass). mbedTLS 3.6 (software only, own configuration `Inc/crypto_test_mbedtls_config.h`) is the reference and
the speed baseline; its bignum/ECP/SHA-256 code runs from the ISRAM as in the TLS examples.

| Group | Checks |
|---|---|
| ChaCha20 | RFC 8439 2.3.2 block and 2.4.2 encryption (aligned, unaligned, in place), counter limit, 26 random lengths/offsets = mbedTLS, speed 64..4096 B |
| SHA-256 | FIPS 180-4 empty, "abc", 448-bit, one million "a" (streamed), 32 random lengths/offsets and 8 random chunkings = mbedTLS, error paths, digest interrupt (PLIC 9), speed 64..16384 B |
| ECDSA P-256 | RFC 6979 key: public key, two deterministic-signature known answers for **both** possible input kinds (prints which one the engine implements and checks the driver claims the same), verify verdicts (bit flips, s = 0, key off the curve), d = 0 and d = n refused, 4 random keys: hw sign = mbedTLS deterministic sign, cross verification both ways, completion interrupt (PLIC 8), speed |
| AES-128-GCM | GCM specification test cases 1-4 on the PIO path then the AXI window, wrong tag/ciphertext/AAD rejected without releasing plaintext, 12-byte tags, 20 random AAD/payload lengths and offsets = mbedTLS (in-place decrypt), end-of-message interrupt (PLIC 3), speed (encrypt, decrypt, PIO) |

## Engine findings (RTL reading, checked on the board where noted)

- **ECDSA input kind.** Up to PDI `profile1_crypto_1712` the IP's "prehash" form still hashes the 32-byte input
  block (`u_ec` gets no form input; the ECDSA ROM programs always hash the message area, 028_Digital_Signature
  675a965): it signs SHA-256(input), so it cannot sign or verify the hash of a longer message (TLS, X.509):
  `NEON_ECDSA_INPUT_MESSAGE`, `neon_tls` leaves ECDSA in software. digital_signature `dev` `14674c6` ("bypass
  internal hash in ECDSA mode", PDI `profile1_1812`) wires the form to the EC engine: for ECDSA in the prehash form
  the hash steps of the ROM (e and the RFC 6979 h1) read the 32-byte block from the buffer as the digest, so
  e = input (`NEON_ECDSA_INPUT_DIGEST`) and `neon_tls` signs and verifies P-256 on the engine; any other form of
  ECDSA sign/verify is refused (ERR.OPUNS). No key generation in this build.
- **AES-GCM.** Decryption is policy A: two passes over the ciphertext (verify, then decrypt). The tag length is
  latched by `key_new` (CFG first). The AXI output window waits without timeout for output that never comes:
  the driver writes at most 128 bytes ahead and checks FIFOSTS before reading; the PIO path never stalls.
- **SHA-256.** Hardware padding and length: streaming start/update/finish; one context, no state copy.
- **ChaCha20.** One 64-byte block per start; the driver overlaps the next block with the XOR of the current one.

## Results

Board run 2026-12-16, PDI `profile1_crypto_1512` (reprogrammed first), target `FX1_FPGA_CAM`, crypto at 100 MHz
(ECDSA core 50 MHz), CPU cycle counts at the CPU clock, software = mbedTLS 3.6.8 on the same CPU:

- 67 checks, 0 failed, `CRYPTO TEST PASS`, `FX1 APP EXIT 00005555`; run 26.9 s, heap minimum free 240464 B,
  task stack minimum free 3613 words.
- IDs read: SHA CAP0 `0x10010002`, ECDSA VERSION `0x00010000`, AES-GCM VERSION `0x00010000` CAP `0x00001003`.
- Interrupts taken through the PLIC: SHA 5 (ID 9), ECDSA 4 (ID 8), AES-GCM 6 (ID 3).
- The ECDSA engine signs SHA-256 of its 32-byte input (input kind `NEON_ECDSA_INPUT_MESSAGE`), so it cannot verify
  a TLS/X.509 signature over an externally computed hash (see the engine findings above).

| Operation | Size | Engine | mbedTLS | Speed-up |
|---|---|---|---|---|
| ChaCha20 | 64 B / 4096 B | 6424 / 10556 kbit/s | 667 / 762 kbit/s | x9.6 / x13.8 |
| SHA-256 | 64 B / 1024 B / 16384 B | 4292 / 26574 / 33838 kbit/s | 751 / 1535 / 1645 kbit/s | x5.7 / x17.3 / x20.5 |
| ECDSA P-256 sign | - | 8.4 ms | 663.7 ms | x79.0 |
| ECDSA P-256 verify | - | 16.0 ms | 2150.5 ms | x134.5 |
| AES-128-GCM encrypt, AXI window | 64 B / 1024 B / 4096 B | 2422 / 8014 / 8815 kbit/s | 79 / 111 / 114 kbit/s | x30.5 / x71.5 / x77.0 |
| AES-128-GCM decrypt, AXI window | 64 B / 4096 B | 1974 / 6150 kbit/s | 78 / 114 kbit/s | x25.1 / x53.7 |
| AES-128-GCM encrypt, PIO | 4096 B | 2949 kbit/s | 114 kbit/s | x25.7 |

Decrypt is slower than encrypt because the driver runs two passes (tag check first, plaintext released only after a
matching tag).

Board run 2026-12-17, PDI `profile1_crypto_1712`: target `FX1_FPGA_CAM` **87 checks, 0 failed** (33.7 s); target
`FX1_FPGA_CAM_DDR` (71 KB image at `0xB0000000`, loaded in 6.4 s) ran the same groups from the DDR4, all AES/SHA/ChaCha20
checks passed. The ECDSA engine still signs SHA-256(input block) (kind MESSAGE, as on PDI 1512): sign 16.7 ms, verify
31.8 ms. AES DMA controller VERSION `0x00010001`, CAP `0x00050042`. AES-128-GCM encryption, CPU cycles at 100 MHz:

| Payload | AXI window | DMA, staged | DMA in place (window `0xA1`) |
|---|---|---|---|
| 64 B | 19726 | 19606 | 17322 |
| 256 B | 35475 | 24464 | 17402 |
| 1200 B | 121528 | 47528 | 18853 (50.9 Mbit/s) |
| 4096 B | 369369 | 124138 | 22327 (146.8 Mbit/s) |

1200 B in place with 1-word bursts: 25905 cycles. About 17k cycles per call are fixed (two DMA channels programmed,
engine and DMA polled).

Board run 2026-12-18, PDI `profile1_1812` (digital_signature `14674c6`): **87 checks, 0 failed** on both `FX1_FPGA_CAM`
(33.8 s) and `FX1_FPGA_CAM_DDR` (33.8 s). The driver's init probe found input kind **DIGEST** (init 1.68 M cycles,
16.8 ms, probe included) and the engine signs the input block as the digest: both RFC 6979 known answers match the
"digest" column, hardware signatures equal mbedTLS deterministic signatures of the same hash, cross verification passes
both ways. ECDSA sign 16.7 ms (mbedTLS 664.2 ms, x39.7), verify 31.8 ms (2151.1 ms, x67.5); AES-GCM DMA, SHA-256 and
ChaCha20 figures as on PDI 1712.

