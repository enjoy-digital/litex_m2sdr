#
# This file is part of LiteX-M2SDR.
#
# OCUDU radio plugin for the LiteX-M2SDR: libocudu_radio_m2sdr.so.
#
# Build libm2sdr first (make -C ../user libm2sdr/libm2sdr.a), then:
#   cmake -S . -B build -DOCUDU_SOURCE_DIR=/path/to/ocudu && cmake --build build
# and run the OCUDU gNB with LD_LIBRARY_PATH pointing to the build directory and
# "device_driver: m2sdr" in its ru_sdr section.
#
# Copyright (c) 2026 Enjoy-Digital <enjoy-digital.fr>
# SPDX-License-Identifier: BSD-2-Clause

cmake_minimum_required(VERSION 3.16)
project(OCUDURadioM2SDR CXX C)

# Release by default (as OCUDU): the assertion paths of OCUDU's headers are only removed when optimized.
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# OCUDU builds with C++17; the plugin must use the headers of the OCUDU version that loads it.
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(OCUDU_SOURCE_DIR "" CACHE PATH "OCUDU source tree (its include/ and external/fmt/include/ are used)")
if(NOT EXISTS "${OCUDU_SOURCE_DIR}/include/ocudu/radio/radio_factory.h")
    message(FATAL_ERROR "Set OCUDU_SOURCE_DIR to an OCUDU source tree (radio_factory.h not found)")
endif()

set(M2SDR_TREE_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..)

find_path(KERNEL_INCLUDE_DIR csr.h REQUIRED
          HINTS ${M2SDR_TREE_ROOT} PATH_SUFFIXES software/kernel NO_DEFAULT_PATH)
find_path(LIBM2SDR_INCLUDE_DIR m2sdr.h REQUIRED
          HINTS ${M2SDR_TREE_ROOT} PATH_SUFFIXES software/user/libm2sdr NO_DEFAULT_PATH)
find_path(LITEETH_INCLUDE_DIR liteeth_udp.h REQUIRED
          HINTS ${M2SDR_TREE_ROOT} PATH_SUFFIXES software/user/libliteeth NO_DEFAULT_PATH)
find_path(AD9361_INCLUDE_DIR ad9361/ad9361.h REQUIRED
          HINTS ${M2SDR_TREE_ROOT} PATH_SUFFIXES software/user NO_DEFAULT_PATH)
find_library(LIBM2SDR_STATIC_LIBRARY libm2sdr.a REQUIRED
             HINTS ${M2SDR_TREE_ROOT} PATH_SUFFIXES software/user/libm2sdr NO_DEFAULT_PATH)

# Libraries libm2sdr.a may depend on, depending on how it was built.
set(M2SDR_EXTRA_LIBRARIES "")
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(LIBUSB QUIET libusb-1.0)
    pkg_check_modules(LIBIBVERBS QUIET libibverbs)
endif()
if(LIBUSB_FOUND)
    list(APPEND M2SDR_EXTRA_LIBRARIES ${LIBUSB_LIBRARIES})
endif()
if(LIBIBVERBS_FOUND)
    list(APPEND M2SDR_EXTRA_LIBRARIES ${LIBIBVERBS_LIBRARIES})
endif()

# OCUDU loads "libocudu_radio_<driver>.so": a MODULE library gets the "lib" prefix.
add_library(ocudu_radio_m2sdr MODULE radio_m2sdr.cpp)
target_include_directories(ocudu_radio_m2sdr PRIVATE
    ${OCUDU_SOURCE_DIR}/include
    ${OCUDU_SOURCE_DIR}/external/fmt/include
    ${LIBM2SDR_INCLUDE_DIR}
    ${KERNEL_INCLUDE_DIR}
    ${LITEETH_INCLUDE_DIR}
    ${AD9361_INCLUDE_DIR})
target_compile_definitions(ocudu_radio_m2sdr PRIVATE USE_LITEPCIE=1)
target_link_libraries(ocudu_radio_m2sdr PRIVATE ${LIBM2SDR_STATIC_LIBRARY} ${M2SDR_EXTRA_LIBRARIES} m pthread)
target_compile_options(ocudu_radio_m2sdr PRIVATE -Wall -Wextra -Wno-unused-parameter)
# Keep libm2sdr's symbols private to the plugin (no clash with the gNB's own symbols).
target_link_options(ocudu_radio_m2sdr PRIVATE -Wl,-Bsymbolic -Wl,--exclude-libs,ALL -Wl,--no-undefined)

install(TARGETS ocudu_radio_m2sdr LIBRARY DESTINATION lib)
