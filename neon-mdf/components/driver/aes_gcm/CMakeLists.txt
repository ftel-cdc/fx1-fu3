if(CONFIG_NEON_MDF_DRIVER_AES_GCM)
  neon_mdf_driver_select_family_source(
    TARGET neon_mdf_driver
    PERIPHERAL aes_gcm
    SOURCES FX1 ${CMAKE_CURRENT_LIST_DIR}/platform/fx1/neon_aes_gcm.c
  )
endif()
