if(CONFIG_NEON_MDF_DRIVER_SHA)
  neon_mdf_driver_select_family_source(
    TARGET neon_mdf_driver
    PERIPHERAL sha
    SOURCES FX1 ${CMAKE_CURRENT_LIST_DIR}/platform/fx1/neon_sha.c
  )
endif()
