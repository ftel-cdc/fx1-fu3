cmake_minimum_required(VERSION 3.25)
project(fx1_crypto_test C ASM)

# FX1_CRYPTO_TEST: known-answer, cross-check (hardware vs mbedTLS software), interrupt and speed tests of the
# crypto accelerators of the FX1 FPGA camera Profile 1 (AES-128-GCM, ChaCha20, SHA-256, ECDSA P-256) through
# the Neon drivers aes_gcm, chacha20, sha and ecdsa. FreeRTOS (FU3 timer tick, PLIC sources 3/7/8/9).
get_filename_component(NEON_MDF_PATH "${CMAKE_CURRENT_SOURCE_DIR}/../../neon-mdf" ABSOLUTE)
include(${NEON_MDF_PATH}/tools/cmake/project.cmake)
# FX1_FPGA_CAM: image in the monitor's window; FX1_FPGA_CAM_DDR (PDI profile1_crypto_1712 on): image in the DDR4
# through the stage-2 loader, which also checks execution from the DDR4.
if(NOT NEON_MDF_TARGET MATCHES "^FX1_FPGA_CAM(_DDR|_DUAL)?$")
  message(FATAL_ERROR "FX1_CRYPTO_TEST runs on the FPGA camera image Profile 1 (cmake --preset FX1_FPGA_CAM or "
                      "FX1_FPGA_CAM_DDR)")
endif()
include(${NEON_MDF_PATH}/cmake/freertos.cmake)
neon_mdf_add_freertos(${NEON_MDF_TARGET} ${CMAKE_CURRENT_SOURCE_DIR}/Inc)

# mbedTLS 3.6 (components/neon_tls/third_party/mbedtls), software crypto only, as the reference and the speed
# baseline. The target keeps the name of the neon_tls library so that fx1_fpga_fast.ld.inc places bignum, ECP
# and SHA-256 in the ISRAM exactly as in the TLS examples (this example does not use neon_tls itself).
set(MBEDTLS_DIR ${NEON_MDF_PATH}/components/neon_tls/third_party/mbedtls)
add_library(neon_mdf_mbedtls STATIC
  ${MBEDTLS_DIR}/library/aes.c ${MBEDTLS_DIR}/library/gcm.c ${MBEDTLS_DIR}/library/chacha20.c
  ${MBEDTLS_DIR}/library/poly1305.c ${MBEDTLS_DIR}/library/chachapoly.c ${MBEDTLS_DIR}/library/cipher.c
  ${MBEDTLS_DIR}/library/cipher_wrap.c ${MBEDTLS_DIR}/library/md.c ${MBEDTLS_DIR}/library/sha256.c
  ${MBEDTLS_DIR}/library/bignum.c ${MBEDTLS_DIR}/library/bignum_core.c ${MBEDTLS_DIR}/library/ecp.c
  ${MBEDTLS_DIR}/library/ecp_curves.c ${MBEDTLS_DIR}/library/ecdsa.c ${MBEDTLS_DIR}/library/hmac_drbg.c
  ${MBEDTLS_DIR}/library/asn1parse.c ${MBEDTLS_DIR}/library/asn1write.c ${MBEDTLS_DIR}/library/platform.c
  ${MBEDTLS_DIR}/library/platform_util.c ${MBEDTLS_DIR}/library/constant_time.c)
target_include_directories(neon_mdf_mbedtls PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/Inc ${MBEDTLS_DIR}/include)
target_include_directories(neon_mdf_mbedtls PRIVATE ${MBEDTLS_DIR}/library)
target_compile_definitions(neon_mdf_mbedtls PUBLIC MBEDTLS_CONFIG_FILE="crypto_test_mbedtls_config.h")
target_link_libraries(neon_mdf_mbedtls PRIVATE ${NEON_MDF_DEVICE_TARGET})
target_compile_options(neon_mdf_mbedtls PRIVATE -w)

neon_mdf_add_executable(fx1_crypto_test Src/main.c Src/test_aes_gcm.c Src/test_chacha20.c Src/test_sha.c
  Src/test_ecdsa.c Src/test_util.c)
target_include_directories(fx1_crypto_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Inc)
target_link_libraries(fx1_crypto_test PRIVATE neon_mdf_mbedtls neon_mdf::freertos)
target_compile_options(fx1_crypto_test PRIVATE -Wall -Wextra)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
if(NEON_MDF_TARGET MATCHES "^FX1_FPGA_CAM_(DDR|DUAL)$")
  set(_crypto_loader --loader $<TARGET_FILE:fx1_fpga_loader>)
  set(_crypto_loader_target fx1_fpga_loader)
endif()
add_custom_target(run-fpga
  COMMAND ${Python3_EXECUTABLE} ${NEON_MDF_PATH}/tools/fx1_fpga/fx1_fpga_uart.py
    --log ${CMAKE_CURRENT_BINARY_DIR}/fpga/console.log
    run $<TARGET_FILE:fx1_crypto_test> ${_crypto_loader} --until "FX1 APP EXIT" --timeout-s 300
  DEPENDS fx1_crypto_test ${_crypto_loader_target}
  USES_TERMINAL VERBATIM)
