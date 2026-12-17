# neon_json: cJSON (third_party/cJSON, git submodule DaveGamble/cJSON v1.7.19, MIT, kept unmodified) for the FX1
# image. port/neon_json_port.h is force-included into cJSON.c and maps the C library functions it calls (heap,
# sprintf/sscanf/strtod for numbers, tolower, strcpy) to port/neon_json_port.c: the image links no C library and
# no global C library symbol is defined here.
set(_cjson_dir ${CMAKE_CURRENT_LIST_DIR}/third_party/cJSON)
if(NOT EXISTS ${_cjson_dir}/cJSON.c)
  message(FATAL_ERROR "neon_json: cJSON submodule missing; run: git submodule update --init "
                      "neon-mdf/components/neon_json/third_party/cJSON")
endif()

add_library(neon_mdf_json STATIC ${_cjson_dir}/cJSON.c port/neon_json_port.c)
add_library(neon_mdf::json ALIAS neon_mdf_json)
target_include_directories(neon_mdf_json PUBLIC ${CMAKE_CURRENT_LIST_DIR} ${_cjson_dir})
# Same value as NEON_JSON_NESTING_LIMIT (neon_json.h).
target_compile_definitions(neon_mdf_json PUBLIC CJSON_NESTING_LIMIT=16)
set_source_files_properties(${_cjson_dir}/cJSON.c PROPERTIES COMPILE_OPTIONS
  "-include;${CMAKE_CURRENT_LIST_DIR}/port/neon_json_port.h;-w")
target_link_libraries(neon_mdf_json PUBLIC neon_mdf::freertos)
target_compile_features(neon_mdf_json PUBLIC c_std_11)
