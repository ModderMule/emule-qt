# rapidyenc — decoder-only static build.
#
# Upstream has no install() rules at all, so everything below the build step is
# done by hand. It builds a static and a shared library; we take the static one,
# under the name the CMake side (find_library) and src/eMuleQt.sln expect.

vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO animetosho/rapidyenc
    REF v1.1.1
    SHA512 22786ee23e7f5aaabf0b08989339713dab4ada64893f64243387ec556d753264e285643e2eb0810450716441446b99e15bf382e6552c4ca5dfb457857371851e
    HEAD_REF master
)

vcpkg_cmake_configure(
    SOURCE_PATH "${SOURCE_PATH}"
    OPTIONS
        # We decode; we never post. Dropping the encoder is most of the build.
        -DDISABLE_ENCODE=ON
        -DDISABLE_DECODE=OFF
        -DDISABLE_CRC=OFF
        # Never BUILD_NATIVE: a binary tuned to the build machine's CPU is not
        # redistributable, and this one ships in a release archive.
        -DBUILD_NATIVE=OFF
)

vcpkg_cmake_build()

file(INSTALL "${SOURCE_PATH}/rapidyenc.h"
     DESTINATION "${CURRENT_PACKAGES_DIR}/include")

# upstream: OUTPUT_NAME rapidyenc, in a subdirectory rapidyenc_static
foreach(_cfg IN ITEMS rel dbg)
    if(_cfg STREQUAL "dbg")
        if(VCPKG_BUILD_TYPE STREQUAL "release")
            continue()
        endif()
        set(_dest "${CURRENT_PACKAGES_DIR}/debug/lib")
    else()
        set(_dest "${CURRENT_PACKAGES_DIR}/lib")
    endif()
    file(GLOB _libs
         "${CURRENT_BUILDTREES_DIR}/${TARGET_TRIPLET}-${_cfg}/rapidyenc_static/*rapidyenc.lib"
         "${CURRENT_BUILDTREES_DIR}/${TARGET_TRIPLET}-${_cfg}/rapidyenc_static/*rapidyenc.a")
    if(NOT _libs)
        message(FATAL_ERROR "rapidyenc: no static library in the ${_cfg} build")
    endif()
    file(INSTALL ${_libs} DESTINATION "${_dest}")
endforeach()

# rapidyenc itself is CC0 and ships no licence file; README.md carries the
# statement. crcutil, which it vendors, has its own Apache-2.0 file.
vcpkg_install_copyright(FILE_LIST
    "${SOURCE_PATH}/README.md"
    "${SOURCE_PATH}/crcutil-1.0/LICENSE")
