cmake_minimum_required(VERSION 3.16)
project(rk3588_dual_pipeline LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(MPP_ROOT "${CMAKE_SOURCE_DIR}/third_party/install" CACHE PATH "Install prefix of rockchip_mpp")

find_path(MPP_INCLUDE_DIR
    NAMES rockchip/rk_mpi.h
    PATHS "${MPP_ROOT}/include" /usr/local/include /usr/include
    NO_DEFAULT_PATH
)
if(NOT MPP_INCLUDE_DIR)
    find_path(MPP_INCLUDE_DIR NAMES rockchip/rk_mpi.h)
endif()

find_library(MPP_LIBRARY
    NAMES rockchip_mpp
    PATHS "${MPP_ROOT}/lib" "${MPP_ROOT}/lib/aarch64-linux-gnu" /usr/local/lib /usr/lib/aarch64-linux-gnu
    NO_DEFAULT_PATH
)
if(NOT MPP_LIBRARY)
    find_library(MPP_LIBRARY NAMES rockchip_mpp)
endif()

if(NOT MPP_INCLUDE_DIR OR NOT MPP_LIBRARY)
    message(FATAL_ERROR
        "rockchip_mpp not found.\n"
        "  MPP_INCLUDE_DIR=${MPP_INCLUDE_DIR}\n"
        "  MPP_LIBRARY=${MPP_LIBRARY}\n"
        "Build third_party/mpp first or pass -DMPP_ROOT=<prefix>."
    )
endif()

message(STATUS "Found rockchip_mpp include: ${MPP_INCLUDE_DIR}")
message(STATUS "Found rockchip_mpp library: ${MPP_LIBRARY}")

get_filename_component(MPP_LIB_DIR "${MPP_LIBRARY}" DIRECTORY)

add_library(rk_codec STATIC
    src/codec/mpp_h264_encoder.cpp
)
target_include_directories(rk_codec
    PUBLIC
        "${CMAKE_SOURCE_DIR}/src"
        "${MPP_INCLUDE_DIR}"
        "${MPP_INCLUDE_DIR}/rockchip"
)
target_link_libraries(rk_codec
    PUBLIC
        "${MPP_LIBRARY}"
        pthread
)
target_compile_options(rk_codec PRIVATE -Wall -Wextra -Werror)

add_library(rk_core STATIC
    src/core/frame_pool.cpp
)
target_include_directories(rk_core
    PUBLIC
        "${CMAKE_SOURCE_DIR}/src"
        "${MPP_INCLUDE_DIR}"
        "${MPP_INCLUDE_DIR}/rockchip"
)
target_link_libraries(rk_core
    PUBLIC
        "${MPP_LIBRARY}"
        pthread
)
target_compile_options(rk_core PRIVATE -Wall -Wextra -Werror)

add_executable(mpp_enc_smoke
    src/day1_mpp_enc_smoke.cpp
)
target_link_libraries(mpp_enc_smoke PRIVATE rk_codec)
target_compile_options(mpp_enc_smoke PRIVATE -Wall -Wextra -Werror)
set_target_properties(mpp_enc_smoke PROPERTIES
    BUILD_RPATH "${MPP_LIB_DIR}"
    INSTALL_RPATH "${MPP_LIB_DIR}"
)

add_executable(day2_dual_bench
    src/day2_dual_branch_bench.cpp
)
target_link_libraries(day2_dual_bench PRIVATE rk_core rk_codec)
target_compile_options(day2_dual_bench PRIVATE -Wall -Wextra -Werror)
set_target_properties(day2_dual_bench PROPERTIES
    BUILD_RPATH "${MPP_LIB_DIR}"
    INSTALL_RPATH "${MPP_LIB_DIR}"
)
