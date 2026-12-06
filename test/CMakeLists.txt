add_executable(platformchannel_test
    platformchannel_test.c
)

target_link_libraries(
    platformchannel_test
    flutterpi_module
    Unity
)

add_test(platformchannel_test platformchannel_test)

add_executable(flutterpi_test
    flutterpi_test.c
)

target_link_libraries(
    flutterpi_test
    flutterpi_module
    Unity
)

add_test(flutterpi_test flutterpi_test)

add_executable(gizlet_config_test
    gizlet_config_test.c
)

target_link_libraries(
    gizlet_config_test
    flutterpi_module
    Unity
)

add_test(gizlet_config_test gizlet_config_test)

add_executable(kms_present_test
    kms_present_test.c
    ../src/pixel_format.c
    ../src/gizlet_perf.c
    ../src/util/collection.c
    ../src/util/bitscan.c
)

target_include_directories(
    kms_present_test
    PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_BINARY_DIR}
)

target_compile_options(
    kms_present_test
    PRIVATE
    -Wall -Wextra -Wno-sign-compare
)

target_link_libraries(
    kms_present_test
    PkgConfig::DRM
    PkgConfig::GBM
    Threads::Threads
    m
    atomic
    Unity
)

add_test(kms_present_test kms_present_test)