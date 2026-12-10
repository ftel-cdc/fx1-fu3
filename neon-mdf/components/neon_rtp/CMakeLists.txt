# Neon RTP: video over RTP/UDP with the payload read by the MAC straight from DRAM
# (neon_eth_transmit_ref). Added by neon_mdf_add_rtp() (cmake/neon_rtp.cmake).
#   neon_rtp_stream.c  RFC 4175 / RFC 6184 packetizers, polled, no OS (bare metal or FreeRTOS)
#   neon_rtp.c         FreeRTOS frame-slot ring and streaming task over the same packetizer
set(_neon_rtp_sources src/neon_rtp_stream.c)
if(NOT CONFIG_NEON_MDF_NET_NO_SYS)
  list(APPEND _neon_rtp_sources src/neon_rtp.c)
endif()
add_library(neon_mdf_rtp STATIC ${_neon_rtp_sources})
add_library(neon_mdf::rtp ALIAS neon_mdf_rtp)
target_include_directories(neon_mdf_rtp PUBLIC ${CMAKE_CURRENT_LIST_DIR})
target_link_libraries(neon_mdf_rtp PUBLIC neon_mdf::net)
if(NOT CONFIG_NEON_MDF_NET_NO_SYS)
  target_link_libraries(neon_mdf_rtp PUBLIC neon_mdf::freertos)
endif()
target_compile_features(neon_mdf_rtp PUBLIC c_std_11)
target_compile_options(neon_mdf_rtp PRIVATE -Wall -Wextra)
