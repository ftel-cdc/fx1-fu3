if(CONFIG_NEON_MDF_DRIVER_CHACHA20)
  neon_mdf_driver_select_family_source(
    TARGET neon_mdf_driver
    PERIPHERAL chacha20
    SOURCES FX1 ${CMAKE_CURRENT_LIST_DIR}/platform/fx1/neon_chacha20.c
  )
endif()
