# JSON component (components/neon_json, cJSON 1.7.19). Call after neon_mdf_add_freertos(); the application then
# links neon_mdf::json and includes neon_json.h.
#   include(${NEON_MDF_PATH}/cmake/neon_json.cmake)
#   neon_mdf_add_json()
function(neon_mdf_add_json)
  if(TARGET neon_mdf::json)
    return()
  endif()
  include(${CMAKE_BINARY_DIR}/config/sdkconfig.cmake)
  if(NOT CONFIG_NEON_MDF_JSON)
    message(FATAL_ERROR "neon_mdf_add_json: enable CONFIG_NEON_MDF_JSON (menuconfig or sdkconfig)")
  endif()
  add_subdirectory("${NEON_MDF_PATH}/components/neon_json" "${CMAKE_CURRENT_BINARY_DIR}/neon-json")
endfunction()
