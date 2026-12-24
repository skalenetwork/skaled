# mldsa-native's portable C code as one static library, as in examples/monolithic_build_multilevel.

cmake_minimum_required(VERSION 3.5...3.10)
project(mldsa_native LANGUAGES C)

add_library(mldsa_native STATIC mldsa_native_all.c)
target_include_directories(mldsa_native PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../mldsa)
target_compile_options(mldsa_native PRIVATE -Wall -Wextra)
set_target_properties(mldsa_native PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
    C_VISIBILITY_PRESET hidden)

install(TARGETS mldsa_native ARCHIVE DESTINATION lib)
install(FILES mldsa_native_all.h mldsa_native_options.h
              ../mldsa/mldsa_native.h ../mldsa/mldsa_native_config.h
        DESTINATION include/mldsa_native)
