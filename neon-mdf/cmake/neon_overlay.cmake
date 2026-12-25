# Overlay component (components/neon_overlay): boxes and labels drawn into I420 frames.
#   include(${NEON_MDF_PATH}/cmake/neon_overlay.cmake)
#   neon_mdf_add_overlay()       # then link neon_mdf::overlay and include neon_overlay.h
function(neon_mdf_add_overlay)
  if(NOT TARGET neon_mdf::overlay)
    add_subdirectory("${NEON_MDF_PATH}/components/neon_overlay" "${CMAKE_CURRENT_BINARY_DIR}/neon-overlay")
  endif()
endfunction()
