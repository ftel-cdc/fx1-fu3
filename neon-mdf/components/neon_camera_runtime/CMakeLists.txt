if(CONFIG_NEON_MDF_CAMERA_RUNTIME)
  add_library(neon_mdf_camera_runtime STATIC
    src/camera_runtime.c src/camera_config.c src/camera_events.c
    src/camera_scheduler.c src/camera_buffers.c src/camera_history.c
    src/camera_jobs.c src/camera_recovery.c src/camera_controls.c src/camera_stats.c src/camera_profiles.c src/camera_feedback.c algorithms/fpt_3a_adapter.c algorithms/fpt_iq_adapter.c)
  add_library(neon_mdf::camera_runtime ALIAS neon_mdf_camera_runtime)
  target_include_directories(neon_mdf_camera_runtime
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/algorithms
      ${CMAKE_CURRENT_SOURCE_DIR}/algorithms/isp_3a/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(neon_mdf_camera_runtime PUBLIC neon_mdf_driver neon_mdf_kconfig)
  target_compile_features(neon_mdf_camera_runtime PUBLIC c_std_11)
  if(NOT TARGET neon_mdf_isp_3a_binary)
    add_library(neon_mdf_isp_3a_binary STATIC IMPORTED GLOBAL)
    set_target_properties(neon_mdf_isp_3a_binary PROPERTIES IMPORTED_LOCATION
      "${CMAKE_CURRENT_SOURCE_DIR}/algorithms/isp_3a/lib/fx1/libisp_3a.a"
      INTERFACE_LINK_LIBRARIES "${NEON_MDF_DEVICE_TARGET};gcc")
  endif()
  target_link_libraries(neon_mdf_camera_runtime PRIVATE neon_mdf_isp_3a_binary)
endif()
