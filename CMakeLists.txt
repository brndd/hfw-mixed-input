cmake_minimum_required(VERSION 3.25)
project(hfw_mixed_input VERSION 0.4.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)

# Statically link MSVC runtime (/MT) so the built DLL has zero external VC++ runtime dependencies
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Git version string
if(NOT DEFINED MOD_VERSION)
    find_package(Git QUIET)
    if(GIT_FOUND)
        execute_process(
            COMMAND ${GIT_EXECUTABLE} describe --tags --always --dirty
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
            OUTPUT_VARIABLE MOD_VERSION
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET
        )
    endif()
    if(NOT MOD_VERSION)
        set(MOD_VERSION "v${PROJECT_VERSION}")
    endif()
endif()

add_compile_definitions(MOD_VERSION="${MOD_VERSION}")

if(MSVC)
    add_compile_options(/utf-8)
endif()

option(ENABLE_VERBOSE_INPUT_LOGGING "Enable verbose frame-by-frame mouse and touchpad logging" OFF)
if(ENABLE_VERBOSE_INPUT_LOGGING)
    add_compile_definitions(VERBOSE_INPUT_LOGGING)
endif()

# SafetyHook + Zydis static library
add_library(safetyhook STATIC
    external/safetyhook/Zydis.c
    external/safetyhook/safetyhook.cpp
)
target_include_directories(safetyhook PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/external/safetyhook
)
target_compile_features(safetyhook PUBLIC cxx_std_23)

# Main DLL target (built as version.dll and staged as plugins/MixedInputFix.dll)
add_library(version SHARED
    src/main.cpp
    src/config.cpp
    src/logger.cpp
    src/scanner.cpp
    src/patches.cpp
    src/proxy.cpp
    src/camera_hook.cpp
    src/context_hook.cpp
    src/steam_input.cpp
    src/version.def
)

target_include_directories(version PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/external/safetyhook
)

if(WIN32)
    target_compile_definitions(version PRIVATE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _CRT_SECURE_NO_WARNINGS
    )
endif()

target_link_libraries(version PRIVATE
    safetyhook
)

if(MINGW)
    target_link_options(version PRIVATE
        -static
        -static-libgcc
        -static-libstdc++
        -s
        ${CMAKE_CURRENT_SOURCE_DIR}/src/version.def
    )
endif()

set_target_properties(version PROPERTIES
    OUTPUT_NAME "version"
    PREFIX ""
    SUFFIX ".dll"
)

# Automatically stage ready-to-install files into build/dist on every build
file(GLOB ASSET_FILES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/assets/*")
set(DIST_DIR "${CMAKE_CURRENT_BINARY_DIR}/dist")
set(DIST_ZIP "${CMAKE_CURRENT_BINARY_DIR}/hfw-mixed-input.zip")

add_custom_command(TARGET version POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${DIST_DIR}/plugins"
    COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:version> "${DIST_DIR}/plugins/MixedInputFix.dll"
    COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:version> "${DIST_DIR}/version.dll"
    COMMAND ${CMAKE_COMMAND} -E copy ${ASSET_FILES} "${DIST_DIR}"
    COMMENT "Staging MixedInputFix.dll, version.dll, and config assets into ${DIST_DIR}"
    VERBATIM
)

add_custom_target(package_zip
    COMMAND ${CMAKE_COMMAND} -E chdir "${DIST_DIR}" ${CMAKE_COMMAND} -E tar cf "${DIST_ZIP}" --format=zip .
    DEPENDS version ${ASSET_FILES}
    COMMENT "Building distributable zip: ${DIST_ZIP}"
    VERBATIM
)

add_custom_target(dist DEPENDS package_zip)
