include(ExternalProject)

if (POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()

set(prefix "${CMAKE_BINARY_DIR}/deps")
set(MLDSA_NATIVE_LIBRARY "${prefix}/lib/${CMAKE_STATIC_LIBRARY_PREFIX}mldsa_native${CMAKE_STATIC_LIBRARY_SUFFIX}")
set(MLDSA_NATIVE_INCLUDE_DIR "${prefix}/include/mldsa_native")
set(mldsa_native_overlay "${CMAKE_CURRENT_LIST_DIR}/mldsa_native")

# The library is configured as a separate project, so the sanitizer flags of the main build do not
# reach it unless they are passed on. Without SANITIZE its C flags are left as they were.
set(mldsa_native_sanitizer_args "")
if (SANITIZE)
    set(mldsa_native_sanitizer_args "-DCMAKE_C_FLAGS=-fsanitize=${SANITIZE} -fno-omit-frame-pointer")
endif()

ExternalProject_Add(
    mldsa_native
    PREFIX "${prefix}"
    DOWNLOAD_NAME mldsa-native-2.1.0.tar.gz
    DOWNLOAD_NO_PROGRESS 1
    URL https://github.com/pq-code-package/mldsa-native/archive/refs/tags/v2.1.0.tar.gz
    URL_HASH SHA256=6983c47f9df878dc327d09bf512ccbf092b8077f8dcde8c7c4c43935f5220a5f
    PATCH_COMMAND ${CMAKE_COMMAND} -E copy_directory "${mldsa_native_overlay}" <SOURCE_DIR>/skaled
    SOURCE_SUBDIR skaled
    CMAKE_ARGS -DCMAKE_INSTALL_PREFIX=${prefix}
               -DCMAKE_BUILD_TYPE=Release
               -DCMAKE_POSITION_INDEPENDENT_CODE=ON
               -DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}
               ${mldsa_native_sanitizer_args}
    LOG_CONFIGURE 1
    LOG_BUILD 1
    LOG_INSTALL 1
    BUILD_BYPRODUCTS "${MLDSA_NATIVE_LIBRARY}"
)

# Rebuild the library when its build files or options change.
ExternalProject_Add_StepDependencies(mldsa_native patch
    "${mldsa_native_overlay}/CMakeLists.txt"
    "${mldsa_native_overlay}/mldsa_native_all.c"
    "${mldsa_native_overlay}/mldsa_native_all.h"
    "${mldsa_native_overlay}/mldsa_native_options.h"
)

add_library(MlDsaNative STATIC IMPORTED)
file(MAKE_DIRECTORY "${MLDSA_NATIVE_INCLUDE_DIR}")  # Must exist.
set_property(TARGET MlDsaNative PROPERTY IMPORTED_LOCATION "${MLDSA_NATIVE_LIBRARY}")
set_property(TARGET MlDsaNative PROPERTY INTERFACE_INCLUDE_DIRECTORIES "${MLDSA_NATIVE_INCLUDE_DIR}")
add_dependencies(MlDsaNative mldsa_native)
