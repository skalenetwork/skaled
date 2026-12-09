# Builds mldsa-native (https://github.com/pq-code-package/mldsa-native) as one static library
# holding ML-DSA-44, -65 and -87 with the portable C backend only, following its
# examples/monolithic_build_multilevel. The library's own Makefile and scripts are not used.

cmake_minimum_required(VERSION 3.5...3.10)
project(mldsa_native LANGUAGES C)

add_library(mldsa_native STATIC mldsa_native_all.c)
target_include_directories(mldsa_native PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../mldsa)
target_compile_options(mldsa_native PRIVATE -std=c99 -Wall -Wextra -fvisibility=hidden)

install(TARGETS mldsa_native ARCHIVE DESTINATION lib)
install(FILES mldsa_native_all.h mldsa_native_options.h
              ../mldsa/mldsa_native.h ../mldsa/mldsa_native_config.h
        DESTINATION include/mldsa_native)
