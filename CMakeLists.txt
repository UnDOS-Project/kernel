cmake_minimum_required(VERSION 3.27)
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
include(cmake/Dependencies.cmake)
if (NOT CMAKE_TOOLCHAIN_FILE)
    set(CMAKE_TOOLCHAIN_FILE "${CMAKE_CURRENT_SOURCE_DIR}/cmake/i686-toolchain.cmake"
            CACHE FILEPATH "Kernel cross-toolchain")
endif ()

project(UnDOSKernel VERSION 0.0.1 LANGUAGES C CXX ASM)

include(cmake/Project.cmake)
include(cmake/AddSubsystem.cmake)

# Kernel threads use a 16 KB stack; flag oversized stack frames at build time.
target_compile_options(undos_warnings INTERFACE
        $<$<COMPILE_LANGUAGE:C,CXX>:-Wframe-larger-than=4096>)

add_subdirectory(KStd)
add_subdirectory(API)
add_subdirectory("${UNDOS_ABI_SOURCE_DIR}" ABI)

add_subdirectory(Source)
add_subdirectory(Components)
add_subdirectory(ELoader)
add_subdirectory(Subsystems/Network)

file(GLOB_RECURSE kernel_header_package_files CONFIGURE_DEPENDS
        RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}"
        "API/include/*.h" "API/include/*.hpp"
        "KStd/include/*.h" "KStd/include/*.hpp"
        "cmake/*.cmake" "cmake/*.ld")
list(APPEND kernel_header_package_files API/CMakeLists.txt KStd/CMakeLists.txt)
list(JOIN kernel_header_package_files "\n" kernel_header_package_manifest)
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/kernel-header-files.txt"
        CONTENT "${kernel_header_package_manifest}\n")
add_custom_command(
        OUTPUT "${CMAKE_BINARY_DIR}/kernel-headers.zip"
        COMMAND "${CMAKE_COMMAND}" -E tar cf "${CMAKE_BINARY_DIR}/kernel-headers.zip"
                --format=zip -- ${kernel_header_package_files}
        DEPENDS ${kernel_header_package_files}
                "${CMAKE_CURRENT_BINARY_DIR}/kernel-header-files.txt"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        VERBATIM)
add_custom_target(kernel-headers ALL DEPENDS "${CMAKE_BINARY_DIR}/kernel-headers.zip")

# Image assembly consumes this manifest, never guesses paths in CMake build trees.
set(artifacts "")
get_property(network_filename GLOBAL PROPERTY UNDOS_SUBSYSTEM_network_FILE)
get_property(network_start GLOBAL PROPERTY UNDOS_SUBSYSTEM_network_START)
foreach (entry IN ITEMS
        "kernel|boot/kernel.elf"
        "network|System/Subsys/${network_filename}")
    string(REPLACE "|" ";" pair "${entry}")
    list(GET pair 0 target)
    list(GET pair 1 destination)
    list(APPEND artifacts
            "\"${destination}\": \"$<TARGET_FILE:${target}>\"")
endforeach ()
list(JOIN artifacts ",\n" artifacts_json)
file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/artifacts-$<CONFIG>.json"
        CONTENT "{ \"files\": {${artifacts_json}}, \"subsystems\": [\"network:${network_start}:/System/Subsys/${network_filename}\"] }\n")
file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/loader-artifacts-$<CONFIG>.json"
        CONTENT "{ \"files\": {\"System/ELoader.elf\": \"$<TARGET_FILE:native_elf_loader>\"} }\n")
