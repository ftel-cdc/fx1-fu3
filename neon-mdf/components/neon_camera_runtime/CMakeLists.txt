if(CONFIG_NEON_MDF_CAMERA_RUNTIME)
  # Removable CPU adapter; no ISP register access or encoder dependency.
  add_library(neon_mdf_camera_yuv_convert STATIC conversions/neon_camera_yuv_convert.c)
  add_library(neon_mdf::camera_yuv_convert ALIAS neon_mdf_camera_yuv_convert)
  target_include_directories(neon_mdf_camera_yuv_convert PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/conversions")
  target_compile_features(neon_mdf_camera_yuv_convert PUBLIC c_std_11)
  target_link_libraries(neon_mdf_camera_yuv_convert PRIVATE ${NEON_MDF_DEVICE_TARGET})
  add_library(neon_mdf_camera_runtime STATIC
    src/camera_runtime.c src/camera_config.c src/camera_events.c
    src/camera_scheduler.c src/camera_buffers.c src/camera_history.c
    src/camera_jobs.c src/camera_recovery.c src/camera_controls.c src/camera_stats.c src/camera_profiles.c src/camera_feedback.c algorithms/isp_3a_adapter.c algorithms/isp_iq_adapter.c)
  add_library(neon_mdf::camera_runtime ALIAS neon_mdf_camera_runtime)
  target_include_directories(neon_mdf_camera_runtime
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/algorithms
      ${CMAKE_CURRENT_SOURCE_DIR}/algorithms/isp_3a/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(neon_mdf_camera_runtime PUBLIC neon_mdf_driver neon_mdf_kconfig neon_mdf::camera_yuv_convert)
  target_compile_features(neon_mdf_camera_runtime PUBLIC c_std_11)
  # All inputs are handed off inside this component; never reach into a
  # producer checkout, even for headers or configure-time probes.
  find_package(Python3 COMPONENTS Interpreter REQUIRED)
  execute_process(COMMAND ${Python3_EXECUTABLE}
    "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/camera_hal/tools/audit_native_isp.py"
    RESULT_VARIABLE _native_audit OUTPUT_VARIABLE _native_report ERROR_VARIABLE _native_error)
  message(STATUS "${_native_report}")
  if(NOT _native_audit EQUAL 0)
    message(FATAL_ERROR "Native ISP handoff rejected: ${_native_error}")
  endif()
  add_custom_target(neon_mdf_native_handoff_check
    COMMAND ${Python3_EXECUTABLE}
      "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/camera_hal/tools/audit_native_isp.py"
    COMMENT "Checking receiver-local native ISP handoff before build" VERBATIM)
  add_dependencies(neon_mdf_camera_runtime neon_mdf_native_handoff_check)
  foreach(_component sdk 3a iq)
    add_library(neon_mdf_native_isp_${_component} STATIC IMPORTED GLOBAL)
    set_target_properties(neon_mdf_native_isp_${_component} PROPERTIES IMPORTED_LOCATION
      "${CMAKE_CURRENT_SOURCE_DIR}/algorithms/isp_3a/lib/fx1/libisp_${_component}.a")
  endforeach()
  # Decoder -> IQ selectors -> 3A stats; normal archive extraction only.
  # isp_sdk.c, managers, HAL and SDK lifecycle are not referenced.
  target_link_libraries(neon_mdf_camera_runtime PRIVATE
    neon_mdf_native_isp_sdk neon_mdf_native_isp_3a neon_mdf_native_isp_iq
    ${NEON_MDF_DEVICE_TARGET} gcc)
endif()
