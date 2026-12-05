# Toolchain shim for the New Nintendo 3DS target, on top of devkitPro's
# 3DS.cmake (devkitARM, libctru, citro3d, picasso, 3dsxtool).
# Usage: cmake -DCMAKE_TOOLCHAIN_FILE=src/3ds/3ds.cmake ...

if(NOT DEFINED ENV{DEVKITPRO})
    if(EXISTS "/opt/devkitpro")
        set(ENV{DEVKITPRO} "/opt/devkitpro")
    else()
        message(FATAL_ERROR "DEVKITPRO is not set; install devkitPro's 3ds-dev")
    endif()
endif()

include("$ENV{DEVKITPRO}/cmake/3DS.cmake")

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# A 3DS pointer does not fit in the PS1's 24-bit primitive tag: keep the PS1
# layout relative to the arena that src/3ds/3ds_os.c places at the start of
# the application heap.
set(PSYZ_ARENA_TAG ON CACHE BOOL
    "Keep the PS1 24-bit primitive tag, relative to a 16 MiB aligned arena")

find_package(Python3 COMPONENTS Interpreter)

# psyz_3ds_title(<target> <title> [ROMFS <dir>])
#
# Builds <target>.3dsx with an SMDH carrying the title. With ROMFS, the
# directory is embedded and mounted as romfs:/ at start-up.
function(psyz_3ds_title target title)
    cmake_parse_arguments(ARG "" "ROMFS" "" ${ARGN})
    set_property(TARGET ${target} PROPERTY PSYZ_3DS_TITLED 1)
    get_target_property(_romfs ${target} PSYZ_3DS_ROMFS)
    if(ARG_ROMFS)
        set(_romfs "${ARG_ROMFS}")
    endif()
    set(_smdh "${CMAKE_CURRENT_BINARY_DIR}/${target}.smdh")
    ctr_generate_smdh(OUTPUT "${_smdh}"
        NAME "${title}"
        DESCRIPTION "Built with PSY-Z"
        AUTHOR "PSY-Z")
    get_target_property(_outdir ${target} RUNTIME_OUTPUT_DIRECTORY)
    get_target_property(_outname ${target} OUTPUT_NAME)
    if(NOT _outdir)
        set(_outdir "${CMAKE_CURRENT_BINARY_DIR}")
    endif()
    if(NOT _outname)
        set(_outname "${target}")
    endif()
    if(_romfs)
        ctr_create_3dsx(${target} SMDH "${_smdh}" ROMFS "${_romfs}"
            OUTPUT "${_outdir}/${_outname}.3dsx")
    else()
        ctr_create_3dsx(${target} SMDH "${_smdh}"
            OUTPUT "${_outdir}/${_outname}.3dsx")
    endif()
endfunction()

# A .3dsx for every executable of the top-level project that links psyz and
# never called psyz_title, so that each sample runs on the console.
# psyz/CMakeLists.txt defers this to the end of the top-level directory.
function(psyz_3ds_default_titles)
    get_property(_targets DIRECTORY "${CMAKE_SOURCE_DIR}"
        PROPERTY BUILDSYSTEM_TARGETS)
    foreach(_t ${_targets})
        get_target_property(_type ${_t} TYPE)
        get_target_property(_titled ${_t} PSYZ_3DS_TITLED)
        get_target_property(_libs ${_t} LINK_LIBRARIES)
        if(_type STREQUAL "EXECUTABLE" AND NOT _titled AND "psyz" IN_LIST _libs)
            psyz_3ds_title(${_t} "${_t}")
        endif()
    endforeach()
endfunction()
