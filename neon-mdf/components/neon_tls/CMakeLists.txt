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

if(CONFIG_NEON_MDF_NET_NO_SYS)
  # Bare metal: no socket API. lwIP's altcp TLS layer (lwip/altcp_tls.h), ported to mbedTLS 3.6,
  # serves raw API users (lwIP MQTT/HTTP clients). Its allocator helpers are used unmodified.
  set(_lwip_apps ${NEON_MDF_PATH}/components/neon_net/third_party/lwip/src/apps/altcp_tls)
  add_library(neon_mdf_tls STATIC
    port/neon_tls_port.c
    port/altcp_tls_mbedtls3.c
    ${_lwip_apps}/altcp_tls_mbedtls_mem.c
  )
  target_include_directories(neon_mdf_tls PRIVATE ${_lwip_apps})
  set_source_files_properties(port/altcp_tls_mbedtls3.c ${_lwip_apps}/altcp_tls_mbedtls_mem.c
                              PROPERTIES COMPILE_OPTIONS "-w")
  # lwipopts.h (LWIP_ALTCP_TLS) and the apps of neon_net reach mbedTLS through this library.
  target_link_libraries(neon_mdf_lwip PUBLIC neon_mdf_tls)
else()
  add_library(neon_mdf_tls STATIC
    src/neon_tls.c
    port/neon_tls_port.c
  )
endif()
add_library(neon_mdf::tls ALIAS neon_mdf_tls)
target_include_directories(neon_mdf_tls PUBLIC ${CMAKE_CURRENT_LIST_DIR})
target_link_libraries(neon_mdf_tls PUBLIC neon_mdf_mbedtls neon_mdf::net)
target_compile_features(neon_mdf_tls PUBLIC c_std_11)
target_compile_options(neon_mdf_tls PRIVATE -Wall -Wextra)
# mbedTLS calls the port (calloc/free, entropy, libc helpers).
target_link_libraries(neon_mdf_mbedtls PUBLIC neon_mdf_tls)
