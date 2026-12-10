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
add_executable(gizlet_app_client_test
    gizlet_app_client_test.c
    ../src/gizlet_app_client.c
)

target_include_directories(
    gizlet_app_client_test
    PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)

target_compile_options(
    gizlet_app_client_test
    PRIVATE
    -Wall -Wextra -Wno-sign-compare
)

target_link_libraries(
    gizlet_app_client_test
    m
    Unity
)

add_test(gizlet_app_client_test gizlet_app_client_test)

if (HAVE_GIZLET_AUDIO)
    add_executable(gizlet_audio_test
        gizlet_audio_test.c
        ../src/gizlet_audio.c
    )

    target_include_directories(
        gizlet_audio_test
        PRIVATE
        ${CMAKE_SOURCE_DIR}/src
    )

    target_compile_options(
        gizlet_audio_test
        PRIVATE
        -Wall -Wextra -Wno-sign-compare
    )

    target_link_libraries(
        gizlet_audio_test
        PkgConfig::LIBGSTREAMER
        PkgConfig::LIBGSTREAMER_AUDIO
        Threads::Threads
        m
        Unity
    )

    add_test(gizlet_audio_test gizlet_audio_test)
endif()
