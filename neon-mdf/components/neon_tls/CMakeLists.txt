# Neon TLS: mbedTLS 3.6.8 (third_party/mbedtls, unmodified) configured by port/include/
# neon_tls_mbedtls_config.h, over lwIP sockets of neon_net. Added by neon_mdf_add_tls().

set(MBEDTLS_DIR ${CMAKE_CURRENT_LIST_DIR}/third_party/mbedtls)
# Every library source; modules the configuration leaves out compile to nothing.
file(GLOB NEON_TLS_MBEDTLS_SOURCES CONFIGURE_DEPENDS ${MBEDTLS_DIR}/library/*.c)

add_library(neon_mdf_mbedtls STATIC ${NEON_TLS_MBEDTLS_SOURCES})
target_include_directories(neon_mdf_mbedtls PUBLIC
  ${CMAKE_CURRENT_LIST_DIR}/port/include
  ${MBEDTLS_DIR}/include
)
target_include_directories(neon_mdf_mbedtls PRIVATE ${MBEDTLS_DIR}/library)
target_compile_definitions(neon_mdf_mbedtls PUBLIC MBEDTLS_CONFIG_FILE="neon_tls_mbedtls_config.h")
target_link_libraries(neon_mdf_mbedtls PUBLIC neon_mdf_kconfig)
target_link_libraries(neon_mdf_mbedtls PRIVATE neon_mdf::net)
# Upstream code is compiled as released.
target_compile_options(neon_mdf_mbedtls PRIVATE -w)
# FX1 dual-core CPU: FreeRTOS polls for interrupts, also at the entry of every function built with -pg (a handshake
# computes for long without a FreeRTOS call).
if(NEON_MDF_FX1_POLLED_IRQ)
  target_compile_options(neon_mdf_mbedtls PRIVATE -pg)
endif()

# lwIP's altcp TLS layer (lwip/altcp_tls.h), ported to mbedTLS 3.6, serves raw API users (lwIP
# MQTT/HTTP clients) in both modes: bare metal, or FreeRTOS inside the tcpip thread / under
# LOCK_TCPIP_CORE(). Its allocator helpers are used unmodified. FreeRTOS adds the socket sessions of
# neon_tls.h.
set(_lwip_apps ${NEON_MDF_PATH}/components/neon_net/third_party/lwip/src/apps/altcp_tls)
set(_neon_tls_sources
  port/neon_tls_port.c
  port/altcp_tls_mbedtls3.c
  ${_lwip_apps}/altcp_tls_mbedtls_mem.c
)
if(NOT CONFIG_NEON_MDF_NET_NO_SYS)
  list(APPEND _neon_tls_sources src/neon_tls.c)
endif()
# ECDHE key pairs made ahead (MBEDTLS_ECDH_GEN_PUBLIC_ALT, neon_tls_ecdhe_refill()).
if(CONFIG_NEON_MDF_TLS_ECDHE_POOL)
  list(APPEND _neon_tls_sources src/neon_tls_ecdhe.c)
endif()
# FX1 crypto engines behind the "Neon:" hooks of mbedTLS (port/include/neon_tls_hw.h). Always built: the
# altcp ciphersuite helpers are in it; without CONFIG_NEON_MDF_TLS_HW_CRYPTO every hook says "not handled".
list(APPEND _neon_tls_sources port/neon_tls_hw.c)
# SRTP AEAD_AES_128_GCM (RFC 7714) for WebRTC media (neon_tls_srtp.h).
if(CONFIG_NEON_MDF_TLS_DTLS_SRTP)
  list(APPEND _neon_tls_sources src/neon_tls_srtp.c)
endif()
add_library(neon_mdf_tls STATIC ${_neon_tls_sources})
target_include_directories(neon_mdf_tls PRIVATE ${_lwip_apps})
set_source_files_properties(port/altcp_tls_mbedtls3.c ${_lwip_apps}/altcp_tls_mbedtls_mem.c
                            PROPERTIES COMPILE_OPTIONS "-w")
# lwipopts.h (LWIP_ALTCP_TLS) and the apps of neon_net reach mbedTLS through this library.
target_link_libraries(neon_mdf_lwip PUBLIC neon_mdf_tls)
add_library(neon_mdf::tls ALIAS neon_mdf_tls)
target_include_directories(neon_mdf_tls PUBLIC ${CMAKE_CURRENT_LIST_DIR})
target_link_libraries(neon_mdf_tls PUBLIC neon_mdf_mbedtls neon_mdf::net)
target_compile_features(neon_mdf_tls PUBLIC c_std_11)
target_compile_options(neon_mdf_tls PRIVATE -Wall -Wextra)
if(CONFIG_NEON_MDF_TLS_HW_CRYPTO)
  if(NOT NEON_MDF_TARGET_${NEON_MDF_TARGET}_FAMILY STREQUAL "FX1")
    message(FATAL_ERROR "CONFIG_NEON_MDF_TLS_HW_CRYPTO needs an FX1 target (FX1 crypto drivers)")
  endif()
  target_link_libraries(neon_mdf_tls PRIVATE neon_mdf_driver)
endif()
# mbedTLS calls the port (calloc/free, entropy, libc helpers).
target_link_libraries(neon_mdf_mbedtls PUBLIC neon_mdf_tls)
