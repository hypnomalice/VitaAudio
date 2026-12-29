# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.16)

if(DEFINED ENV{VITASDK} AND NOT DEFINED CMAKE_TOOLCHAIN_FILE)
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "VitaSDK toolchain file")
endif()

project(VitaAudio VERSION 1.0.0 LANGUAGES C)

if(NOT VITA)
    message(FATAL_ERROR "VitaAudio requires the PS Vita (VitaSDK) toolchain")
endif()

add_library(VitaAudio STATIC
    src/vaud_codecs.c
    src/vaud_mixer.c
    src/vaud_vita.c
)
add_library(VitaAudio::VitaAudio ALIAS VitaAudio)

set_target_properties(VitaAudio PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)

target_include_directories(VitaAudio
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

target_compile_options(VitaAudio PRIVATE
    -Wall -Wextra -Wno-unused-parameter
    -ffunction-sections -fdata-sections
    -mcpu=cortex-a9 -mtune=cortex-a9 -mfpu=neon
    -fomit-frame-pointer -fno-math-errno -fno-trapping-math
)

target_link_libraries(VitaAudio PUBLIC
    SceAudio_stub
    SceKernelThreadMgr_stub
    SceLibKernel_stub
    m
)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

install(TARGETS VitaAudio
    EXPORT VitaAudioTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
)
install(DIRECTORY include/vitaaudio DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT VitaAudioTargets
    FILE VitaAudioTargets.cmake
    NAMESPACE VitaAudio::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/VitaAudio
)
configure_package_config_file(
    cmake/VitaAudioConfig.cmake.in
    "${CMAKE_CURRENT_BINARY_DIR}/VitaAudioConfig.cmake"
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/VitaAudio
)
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/VitaAudioConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/VitaAudioConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/VitaAudioConfigVersion.cmake"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/VitaAudio
)
configure_file(
    cmake/vitaaudio.pc.in
    "${CMAKE_CURRENT_BINARY_DIR}/vitaaudio.pc"
    @ONLY
)
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/vitaaudio.pc"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig
)
