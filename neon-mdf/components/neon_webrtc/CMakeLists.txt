# neon_webrtc: WebRTC WHIP publisher on libpeer (third_party/libpeer, git submodule sepfy/libpeer, kept
# unmodified). The Neon changes to libpeer live in patches/*.patch: at configure time the libpeer sources are
# copied into the build tree and the patches applied there (patch -p1, in name order). Platform glue for
# FreeRTOS + lwIP + the FX1 image (no C library) is in port/; DTLS-SRTP/SRTP come from neon_tls
# (CONFIG_NEON_MDF_TLS_DTLS_SRTP), the H.264 RTP packetizer, ICE agent and DTLS state machine from libpeer.
set(_libpeer_dir ${CMAKE_CURRENT_LIST_DIR}/third_party/libpeer)
set(_libpeer_build ${CMAKE_CURRENT_BINARY_DIR}/libpeer)
if(NOT EXISTS ${_libpeer_dir}/src/peer_connection.c)
  message(FATAL_ERROR "neon_webrtc: libpeer submodule missing; run: git submodule update --init "
                      "neon-mdf/components/neon_webrtc/third_party/libpeer (no recursive init needed)")
endif()
file(GLOB _libpeer_patches ${CMAKE_CURRENT_LIST_DIR}/patches/*.patch)
list(SORT _libpeer_patches)
find_program(NEON_WEBRTC_PATCH patch REQUIRED)
file(REMOVE_RECURSE ${_libpeer_build})
file(COPY ${_libpeer_dir}/src DESTINATION ${_libpeer_build})
foreach(_patch IN LISTS _libpeer_patches)
  execute_process(COMMAND ${NEON_WEBRTC_PATCH} -p1 --forward --quiet -d ${_libpeer_build} -i ${_patch}
                  RESULT_VARIABLE _patch_result OUTPUT_VARIABLE _patch_output ERROR_VARIABLE _patch_output)
  if(NOT _patch_result EQUAL 0)
    message(FATAL_ERROR "neon_webrtc: ${_patch} does not apply to libpeer:\n${_patch_output}")
  endif()
endforeach()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_libpeer_patches} ${_libpeer_dir}/src/dtls_srtp.c
             ${_libpeer_dir}/src/peer_connection.c ${_libpeer_dir}/src/sdp.c ${_libpeer_dir}/src/ice.c)

# libpeer core: ICE agent (host + server-reflexive candidates, patch 0011), STUN, DTLS-SRTP, RTP/RTCP, SDP; with
# CONFIG_NEON_MDF_WEBRTC_DATACHANNEL the internal SCTP of data channels (CONFIG_USE_USRSCTP=0, reliable with patch
# 0012), otherwise stubs (port/neon_webrtc_sctp_stubs.c). Not built: mDNS (stub in port/),
# the MQTT/HTTP signaling client (coreHTTP/coreMQTT/cJSON; neon_webrtc does WHIP itself, peer mode leaves signaling
# to the application), libsrtp (neon_tls_srtp), usrsctp.
set(_libpeer_sources address.c agent.c base64.c dtls_srtp.c ice.c peer_connection.c ports.c rtcp.c rtp.c sdp.c
    socket.c stun.c utils.c)
if(CONFIG_NEON_MDF_WEBRTC_DATACHANNEL)
  list(APPEND _libpeer_sources sctp.c)
endif()
list(TRANSFORM _libpeer_sources PREPEND ${_libpeer_build}/src/)
if(NOT CONFIG_NEON_MDF_WEBRTC_DATACHANNEL)
  list(APPEND _libpeer_sources port/neon_webrtc_sctp_stubs.c) # no data channels: libpeer's SCTP left out
endif()

add_library(neon_mdf_libpeer STATIC ${_libpeer_sources} port/neon_webrtc_libpeer_port.c)
target_include_directories(neon_mdf_libpeer PUBLIC ${_libpeer_build}/src PRIVATE ${CMAKE_CURRENT_LIST_DIR}/port)
target_compile_definitions(neon_mdf_libpeer PUBLIC
  CONFIG_USE_LWIP=1 CONFIG_USE_USRSCTP=0 CONFIG_DTLS_USE_ECDSA=1 DISABLE_PEER_SIGNALING=1 CONFIG_MBEDTLS_DEBUG=0
  LOG_REDIRECT=1 LOG_LEVEL=${CONFIG_NEON_MDF_WEBRTC_LOG_LEVEL}
  # Receive side unused (publisher): small reassembly buffer instead of 100 KiB.
  CONFIG_MAX_NALU_SIZE=4096)
if(CONFIG_NEON_MDF_WEBRTC_SDP_NAMED_MIDS)
  target_compile_definitions(neon_mdf_libpeer PUBLIC CONFIG_SDP_NAMED_MIDS=1)
else()
  target_compile_definitions(neon_mdf_libpeer PUBLIC CONFIG_SDP_NAMED_MIDS=0)
endif()
if(CONFIG_NEON_MDF_WEBRTC_TURN_CLIENT)
  target_compile_definitions(neon_mdf_libpeer PUBLIC CONFIG_ICE_TURN_CLIENT=1)
endif()
if(CONFIG_NEON_MDF_WEBRTC_ICE_RX_LOG)
  target_compile_definitions(neon_mdf_libpeer PUBLIC CONFIG_ICE_RX_LOG=${CONFIG_NEON_MDF_WEBRTC_ICE_RX_LOG})
endif()
if(CONFIG_NEON_MDF_WEBRTC_H264_PT)
  target_compile_definitions(neon_mdf_libpeer PUBLIC CONFIG_H264_PAYLOAD_TYPE=${CONFIG_NEON_MDF_WEBRTC_H264_PT})
endif()
if(CONFIG_NEON_MDF_WEBRTC_SHARED_IDENTITY)
  target_compile_definitions(neon_mdf_libpeer PUBLIC CONFIG_DTLS_SHARED_IDENTITY=1)
else()
  target_compile_definitions(neon_mdf_libpeer PUBLIC CONFIG_DTLS_SHARED_IDENTITY=0)
endif()
target_compile_options(neon_mdf_libpeer PRIVATE
  -include ${CMAKE_CURRENT_LIST_DIR}/port/neon_webrtc_libpeer_port.h -w)
target_link_libraries(neon_mdf_libpeer PUBLIC neon_mdf_tls neon_mdf_mbedtls neon_mdf::net neon_mdf::freertos)

add_library(neon_mdf_webrtc STATIC src/neon_webrtc.c)
add_library(neon_mdf::webrtc ALIAS neon_mdf_webrtc)
target_include_directories(neon_mdf_webrtc PUBLIC ${CMAKE_CURRENT_LIST_DIR} PRIVATE ${CMAKE_CURRENT_LIST_DIR}/port)
target_link_libraries(neon_mdf_webrtc PUBLIC neon_mdf_libpeer neon_mdf::tls neon_mdf::net neon_mdf::freertos)
target_compile_features(neon_mdf_webrtc PUBLIC c_std_11)
target_compile_options(neon_mdf_webrtc PRIVATE -Wall -Wextra)
if(CONFIG_NEON_MDF_WEBRTC_LOOP_MS)
  target_compile_definitions(neon_mdf_webrtc PRIVATE NEON_WEBRTC_LOOP_MS=${CONFIG_NEON_MDF_WEBRTC_LOOP_MS}U)
endif()
if(CONFIG_NEON_MDF_WEBRTC_MAX_SESSIONS)
  target_compile_definitions(neon_mdf_webrtc PRIVATE NEON_WEBRTC_MAX_SESSIONS=${CONFIG_NEON_MDF_WEBRTC_MAX_SESSIONS}U)
endif()
