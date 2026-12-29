# neon_overlay: boxes and labels in I420 frames (plain C, no dependency). Added by neon_mdf_add_overlay().
add_library(neon_mdf_overlay STATIC src/neon_overlay.c)
add_library(neon_mdf::overlay ALIAS neon_mdf_overlay)
target_include_directories(neon_mdf_overlay PUBLIC ${CMAKE_CURRENT_LIST_DIR})
target_compile_features(neon_mdf_overlay PUBLIC c_std_11)
target_compile_options(neon_mdf_overlay PRIVATE -Wall -Wextra)
# FX1 dual-core CPU: FreeRTOS polls for interrupts, also at the entry of every function built with -pg.
if(NEON_MDF_FX1_POLLED_IRQ)
  target_compile_options(neon_mdf_overlay PRIVATE -pg)
endif()
if(NEON_MDF_DEVICE_TARGET)
  target_link_libraries(neon_mdf_overlay PRIVATE ${NEON_MDF_DEVICE_TARGET})
endif()
