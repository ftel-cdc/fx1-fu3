add_library(neon_device_estimation STATIC
    FX1FVPPerfModel.cpp
    FX1FVPMemModel.cpp
    FX1FVPAnalyser.cpp
    AlphaBetaTilingSearch.cpp
)

target_include_directories(neon_device_estimation PUBLIC
    "${CMAKE_SOURCE_DIR}"
    "${NEON_INCLUDE_ROOT}"
)

target_link_libraries(neon_device_estimation PUBLIC
    neon_analyse
)

set_target_properties(neon_device_estimation PROPERTIES
    CXX_STANDARD 17
    POSITION_INDEPENDENT_CODE ON
)

add_executable(fx1-estimator
    FX1EstimationCLI.cpp
)

target_include_directories(fx1-estimator PRIVATE
    "${CMAKE_SOURCE_DIR}"
    "${NEON_INCLUDE_ROOT}"
)

target_link_libraries(fx1-estimator PRIVATE
    neon_device_estimation
)

set_target_properties(fx1-estimator PROPERTIES
    CXX_STANDARD 17
)

add_executable(fx1-estimate-vs-measured
    EstimateVsMeasuredCLI.cpp
)

target_include_directories(fx1-estimate-vs-measured PRIVATE
    "${CMAKE_SOURCE_DIR}"
    "${NEON_INCLUDE_ROOT}"
)

target_link_libraries(fx1-estimate-vs-measured PRIVATE
    neon_device_estimation
)

set_target_properties(fx1-estimate-vs-measured PROPERTIES
    CXX_STANDARD 17
)
