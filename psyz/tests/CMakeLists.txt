cmake_minimum_required(VERSION 3.21..3.31)
project(psyz_tests C)

add_subdirectory(../../ztest ztest)
add_subdirectory(../ build)

set(PSYZ_TEST_SOURCES
    test_main.c
    test_libapi.c
    test_events.c
    test_dma.c
    test_libgte.c
    test_libgpu.c
    test_arena.c
    test_libgs.c
    test_rgb24.c
    test_libcd.c
    test_libspu.c
    test_libpress.c
    test_mdec.c
    test_video.c
    test_vlc_compat.c
    frontbuffer_psyz.c
)

# the New 3DS renderer's CPU side is plain C, tested on every target; the
# 3DS build of psyz already has it
list(APPEND PSYZ_TEST_SOURCES test_3ds_texcache.c)
if(NOT NINTENDO_3DS)
    list(APPEND PSYZ_TEST_SOURCES ../src/3ds/3ds_texcache.c)
endif()

add_executable(${PROJECT_NAME} ${PSYZ_TEST_SOURCES})
set_target_properties(${PROJECT_NAME} PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_link_libraries(${PROJECT_NAME} PRIVATE ztest psyz)
if(IS_PPSSPP_EMU)
    target_compile_definitions(${PROJECT_NAME} PRIVATE IS_PPSSPP_EMU=1)
endif()
if(NINTENDO_3DS)
    target_sources(${PROJECT_NAME} PRIVATE test_3ds_exit.c)
    # the expected images travel in the .3dsx's romfs; ztest reads from
    # romfs:/ when it finds the marker file
    set(_romfs ${CMAKE_CURRENT_BINARY_DIR}/romfs)
    file(GLOB_RECURSE _expected CONFIGURE_DEPENDS
        ${CMAKE_CURRENT_SOURCE_DIR}/expected/*.png)
    file(REMOVE_RECURSE ${_romfs})
    file(COPY ${CMAKE_CURRENT_SOURCE_DIR}/expected DESTINATION ${_romfs}
         PATTERN "*.actual.png" EXCLUDE)
    file(WRITE ${_romfs}/ztest.romfs "")
    set_target_properties(${PROJECT_NAME} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        OUTPUT_NAME psyz_tests_3ds
        PSYZ_3DS_ROMFS ${_romfs})
endif()
psyz_title(${PROJECT_NAME} "PsyZ Tests")

if(PLATFORM_PSP)
    set_target_properties(${PROJECT_NAME} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        OUTPUT_NAME psyz_tests_psp)
else()
    enable_testing()
    add_test(NAME psyz_tests COMMAND ${PROJECT_NAME}
             WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
endif()
