cmake_minimum_required(VERSION 3.14)
project(rk3588_m10_single VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

add_compile_options(-Wall -Wextra)
add_definitions(-DUSE_RK3588 -DISP_HW_V30)

option(M10_ENABLE_RKAIQ "Enable RKAIQ AF/AE and hardware media backend" ON)
option(M10_SINGLE_BUILD_TESTS "Build host unit tests" ON)

if(CMAKE_SYSROOT)
    set(RKAIQ_INCLUDE_DIRS
        ${CMAKE_SYSROOT}/usr/include/rkaiq
        ${CMAKE_SYSROOT}/usr/include/rkaiq/common
        ${CMAKE_SYSROOT}/usr/include/rkaiq/uAPI
        ${CMAKE_SYSROOT}/usr/include/rkaiq/uAPI2
        ${CMAKE_SYSROOT}/usr/include/rkaiq/isp
        ${CMAKE_SYSROOT}/usr/include/rkaiq/algos
        ${CMAKE_SYSROOT}/usr/include/rk_stream
        ${CMAKE_SYSROOT}/usr/include/rga
        ${CMAKE_SYSROOT}/usr/include/rockchip
    )
    link_directories(${CMAKE_SYSROOT}/usr/lib)
endif()

find_path(RKAIQ_STATS_HEADER rk_aiq_types.h PATHS ${RKAIQ_INCLUDE_DIRS} NO_DEFAULT_PATH)
if(RKAIQ_STATS_HEADER)
    message(STATUS "rkaiq stats headers: ${RKAIQ_STATS_HEADER}")
else()
    message(WARNING "rkaiq stats headers not found: hardware media/RKAIQ will be compiled in stub/host mode")
endif()

set(LIXIN_CXX_UTILS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../lixin_cxx_utils" CACHE PATH "Path to lixin_cxx_utils (log_utils & spdlog headers)")
if(NOT EXISTS "${LIXIN_CXX_UTILS_DIR}/3rd_party/spdlog/spdlog.h")
    if(DEFINED ENV{HOME} AND EXISTS "$ENV{HOME}/Projects/lixin_cxx_utils/3rd_party/spdlog/spdlog.h")
        set(LIXIN_CXX_UTILS_DIR "$ENV{HOME}/Projects/lixin_cxx_utils")
    endif()
endif()
if(NOT EXISTS "${LIXIN_CXX_UTILS_DIR}/3rd_party/spdlog/spdlog.h")
    message(FATAL_ERROR "spdlog headers not found under '${LIXIN_CXX_UTILS_DIR}/3rd_party/spdlog'")
endif()

find_package(Threads REQUIRED)

# Submodules
set(RKDV_AF_CORE_ENABLE_RKAIQ ON CACHE BOOL "" FORCE)
set(RKDV_AF_CORE_ISP_VERSION "ISP30" CACHE STRING "" FORCE)
set(RKDV_AF_CORE_DEFAULT_FV_POLICY "ISP30_HARD_FLOOR" CACHE STRING "" FORCE)
set(RKDV_AF_CORE_RKAIQ_INCLUDE_DIRS "${RKAIQ_INCLUDE_DIRS}" CACHE STRING "" FORCE)
add_subdirectory(3rd_party/rkdv_af_core)
add_subdirectory(3rd_party/rkdv_m10_lens)

set(RKDV_AF_RUNTIME_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(RKDV_AF_RUNTIME_ENABLE_HTTP ON CACHE BOOL "" FORCE)
set(RKDV_AF_RUNTIME_ENABLE_RTSP_PACKETIZER ON CACHE BOOL "" FORCE)
set(RKDV_AF_RUNTIME_ENABLE_M10_RUNTIME ON CACHE BOOL "" FORCE)
if(M10_ENABLE_RKAIQ AND RKAIQ_STATS_HEADER)
    set(RKDV_AF_RUNTIME_ENABLE_STREAM_VIDEO_OUT ON CACHE BOOL "" FORCE)
    set(RKDV_AF_RUNTIME_ENABLE_MPP_ENCODER ON CACHE BOOL "" FORCE)
else()
    set(RKDV_AF_RUNTIME_ENABLE_STREAM_VIDEO_OUT OFF CACHE BOOL "" FORCE)
    set(RKDV_AF_RUNTIME_ENABLE_MPP_ENCODER OFF CACHE BOOL "" FORCE)
endif()
set(RKDV_AF_RUNTIME_JSON_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rd_party/json" CACHE PATH "" FORCE)
set(RKDV_AF_RUNTIME_RTSP_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rd_party/rtsp/include" CACHE PATH "" FORCE)
set(RKDV_AF_RUNTIME_RKAIQ_INCLUDE_DIRS "${RKAIQ_INCLUDE_DIRS}" CACHE STRING "" FORCE)
add_subdirectory(3rd_party/rkdv_af_runtime)

# Layer 1: interfaces
add_library(m10_single_interfaces INTERFACE)
target_include_directories(m10_single_interfaces INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app
    ${CMAKE_CURRENT_SOURCE_DIR}/src/media
    ${CMAKE_CURRENT_SOURCE_DIR}/src/http
)
target_compile_features(m10_single_interfaces INTERFACE cxx_std_17)
target_link_libraries(m10_single_interfaces INTERFACE
    rkdv_af_core_interfaces
    rkdv_af_runtime_interfaces
    rkdv_m10_lens
    rkdv_m10_lens_af_profile
)

# Layer 2: app support (config, LixinLogger bridge, shared rkdv_m10_runtime)
add_library(m10_single_app STATIC
    3rd_party/iniparser/iniparser.c
    3rd_party/iniparser/dictionary.c
    src/app/m10_config_loader.cpp
    src/app/m10_log.cpp
)
set_source_files_properties(
    3rd_party/iniparser/iniparser.c
    3rd_party/iniparser/dictionary.c
    PROPERTIES COMPILE_OPTIONS "-w"
)
target_include_directories(m10_single_app
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src/app
        ${CMAKE_CURRENT_SOURCE_DIR}/3rd_party/iniparser
        ${LIXIN_CXX_UTILS_DIR}
        ${LIXIN_CXX_UTILS_DIR}/3rd_party
)
target_link_libraries(m10_single_app PUBLIC
    m10_single_interfaces
    rkdv_af_core
    rkdv_m10_runtime
    Threads::Threads
)
if(TARGET rkdv_af_rkaiq)
    target_link_libraries(m10_single_app PUBLIC rkdv_af_rkaiq)
endif()

# Layer 3: MPP RTSP packetizer / encoder & SingleCam pipeline
add_library(m10_single_media STATIC)
target_include_directories(m10_single_media PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/media
    ${CMAKE_CURRENT_SOURCE_DIR}/3rd_party/rtsp/include
)
target_link_libraries(m10_single_media PUBLIC
    m10_single_app
    rkdv_mpp_rtsp_packetizer
    Threads::Threads
)

if(M10_ENABLE_RKAIQ AND RKAIQ_STATS_HEADER)
    target_sources(m10_single_media PRIVATE
        src/media/rockit_jpeg_venc.cpp
        src/media/singlecam_pipeline_manager.cpp
    )
    target_compile_definitions(m10_single_media PUBLIC M10_SINGLE_HAVE_HW_MEDIA=1)
    target_include_directories(m10_single_media PUBLIC
        ${RKAIQ_INCLUDE_DIRS}
    )
    target_link_libraries(m10_single_media PUBLIC
        rkdv_stream_video_out
        rkdv_mpp_rtsp_encoder
        rga
        rockchip_mpp
        rockit
        rkaiq
        ${CMAKE_CURRENT_SOURCE_DIR}/3rd_party/rtsp/lib/librtsp.a
        dl
        m
    )
else()
    target_sources(m10_single_media PRIVATE
        src/media/singlecam_pipeline_stub.cpp
    )
endif()

# Main executable (built when hardware media is enabled, or host stub)
add_executable(m10_single_server
    src/main.cpp
    src/http/af_http_server.cpp
)
target_include_directories(m10_single_server PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/http
    ${CMAKE_CURRENT_SOURCE_DIR}/3rd_party/json
    ${LIXIN_CXX_UTILS_DIR}
    ${LIXIN_CXX_UTILS_DIR}/3rd_party
)
target_link_libraries(m10_single_server PRIVATE m10_single_media rkdv_af_http)

if(M10_SINGLE_BUILD_TESTS)
    enable_testing()

    add_executable(test_singlecam_contract
        tests/unit/test_singlecam_contract.cpp
        src/http/af_http_server.cpp
    )
    target_include_directories(test_singlecam_contract PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/http
        ${CMAKE_CURRENT_SOURCE_DIR}/3rd_party/json
        ${LIXIN_CXX_UTILS_DIR}
        ${LIXIN_CXX_UTILS_DIR}/3rd_party
    )
    target_compile_definitions(test_singlecam_contract PRIVATE M10_SINGLE_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(test_singlecam_contract PRIVATE m10_single_media rkdv_af_http)
    add_test(NAME test_singlecam_contract COMMAND test_singlecam_contract WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

    add_executable(test_mpp_rtsp_packetizer
        tests/unit/test_mpp_rtsp_packetizer.cpp
    )
    target_link_libraries(test_mpp_rtsp_packetizer PRIVATE m10_single_media)
    add_test(NAME test_mpp_rtsp_packetizer COMMAND test_mpp_rtsp_packetizer WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
endif()

message(STATUS "Configured rk3588_m10_single successfully.")
