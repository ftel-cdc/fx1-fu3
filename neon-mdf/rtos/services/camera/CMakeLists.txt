add_library(neon_mdf_camera_freertos STATIC neon_camera_freertos.c neon_camera_compute_freertos.c)
add_library(neon_mdf::camera_freertos ALIAS neon_mdf_camera_freertos)
target_include_directories(neon_mdf_camera_freertos PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(neon_mdf_camera_freertos PUBLIC c_std_11)
target_link_libraries(neon_mdf_camera_freertos PUBLIC neon_mdf::camera_runtime neon_mdf::isp_session_fx1 neon_mdf::freertos)
# Service is added from app scope; read the generated header in the C source.
target_compile_definitions(neon_mdf_camera_freertos PRIVATE NEON_CAMERA_HAS_SDKCONFIG=1)
