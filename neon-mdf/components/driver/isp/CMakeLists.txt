# Single device claim and single production session backend.
add_library(neon_mdf_isp_claim STATIC platform/common/neon_isp_claim.c)
target_compile_features(neon_mdf_isp_claim PUBLIC c_std_11)
target_link_libraries(neon_mdf_isp_claim PRIVATE ${NEON_MDF_DEVICE_TARGET})
target_include_directories(neon_mdf_isp_claim PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(neon_mdf_driver PUBLIC neon_mdf_isp_claim)

if(CONFIG_NEON_MDF_CAMERA_FX1_BACKEND)
  if(NOT NEON_MDF_TARGET_${NEON_MDF_TARGET}_FAMILY STREQUAL "FX1")
    message(FATAL_ERROR "Camera register session backend requires FX1")
  endif()
  add_library(neon_mdf_isp_session_fx1 STATIC
    platform/fx1/fx1_isp_irq.c platform/fx1/fx1_isp_backend.c platform/fx1/fx1_isp_profile_txn.c platform/fx1/fx1_isp_stats.c
    platform/fx1/fx1_isp_iq_loader.c platform/fx1/fx1_isp_iq_tables.c)
  add_library(neon_mdf::isp_session_fx1 ALIAS neon_mdf_isp_session_fx1)
  target_include_directories(neon_mdf_isp_session_fx1 PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")
  target_include_directories(neon_mdf_isp_session_fx1 PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/../../neon_camera_runtime/algorithms/isp_3a/include")
  target_compile_features(neon_mdf_isp_session_fx1 PUBLIC c_std_11)
  target_link_libraries(neon_mdf_isp_session_fx1 PUBLIC neon_mdf_isp_claim ${NEON_MDF_DEVICE_TARGET})
endif()
