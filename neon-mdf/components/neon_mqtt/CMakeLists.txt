# neon_mqtt: MQTT 3.1.1 client on coreMQTT (third_party/coreMQTT, git submodule FreeRTOS/coreMQTT v2.3.1, MIT,
# kept unmodified) with a neon_tls / lwIP socket transport (src/neon_mqtt.c). port/core_mqtt_config.h configures
# coreMQTT (receive gap, PINGRESP timeout, error logs to the console). Added by neon_mdf_add_mqtt().
set(_coremqtt_dir ${CMAKE_CURRENT_LIST_DIR}/third_party/coreMQTT/source)
if(NOT EXISTS ${_coremqtt_dir}/core_mqtt.c)
  message(FATAL_ERROR "neon_mqtt: coreMQTT submodule missing; run: git submodule update --init "
                      "neon-mdf/components/neon_mqtt/third_party/coreMQTT")
endif()

add_library(neon_mdf_coremqtt STATIC ${_coremqtt_dir}/core_mqtt.c ${_coremqtt_dir}/core_mqtt_serializer.c
            ${_coremqtt_dir}/core_mqtt_state.c)
target_include_directories(neon_mdf_coremqtt PUBLIC ${_coremqtt_dir}/include ${_coremqtt_dir}/interface
                           ${CMAKE_CURRENT_LIST_DIR}/port)
# NDEBUG: coreMQTT's assert() checks compile out (the image has no __assert_func).
target_compile_options(neon_mdf_coremqtt PRIVATE -w)
target_compile_definitions(neon_mdf_coremqtt PRIVATE NDEBUG)

add_library(neon_mdf_mqtt STATIC src/neon_mqtt.c)
add_library(neon_mdf::mqtt ALIAS neon_mdf_mqtt)
target_include_directories(neon_mdf_mqtt PUBLIC ${CMAKE_CURRENT_LIST_DIR})
target_link_libraries(neon_mdf_mqtt PUBLIC neon_mdf_coremqtt neon_mdf::tls neon_mdf::net neon_mdf::freertos)
target_compile_features(neon_mdf_mqtt PUBLIC c_std_11)
target_compile_options(neon_mdf_mqtt PRIVATE -Wall -Wextra)
# coreMQTT logs through the client (neon_mqtt_port_log).
target_link_libraries(neon_mdf_coremqtt PUBLIC neon_mdf_mqtt)
