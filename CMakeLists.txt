cmake_minimum_required(VERSION 3.25)
project(qdcg LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_COLOR_DIAGNOSTICS ON)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

foreach(_qdcg_cfg IN ITEMS DEBUG RELEASE RELWITHDEBINFO MINSIZEREL)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_${_qdcg_cfg} ${CMAKE_BINARY_DIR}/bin)
    set(CMAKE_LIBRARY_OUTPUT_DIRECTORY_${_qdcg_cfg} ${CMAKE_BINARY_DIR}/lib)
    set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY_${_qdcg_cfg} ${CMAKE_BINARY_DIR}/lib)
endforeach()
unset(_qdcg_cfg)

option(QDCG_BUILD_TESTS "Build unit tests" ON)
option(QDCG_WERROR "Treat warnings as errors in Release builds" ON)
option(QDCG_STATIC_RELEASE "Link Release executables against the static C/C++ runtime" ON)

if(QDCG_STATIC_RELEASE AND MSVC)
    if(VCPKG_TARGET_TRIPLET MATCHES "-static$")
        set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    else()
        message(STATUS
            "QDCG_STATIC_RELEASE: keeping the dynamic MSVC CRT to match the "
            "dependency triplet (use a *-static triplet for a static CRT)")
    endif()
endif()

add_library(qdcg-compile-flags INTERFACE)
add_library(qdcg::compile-flags ALIAS qdcg-compile-flags)

target_compile_options(qdcg-compile-flags INTERFACE
    "$<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-Wall;-Wextra;-Wpedantic>"
    "$<$<CXX_COMPILER_ID:MSVC>:/W4;/permissive->"
    "$<$<AND:$<CXX_COMPILER_ID:GNU,Clang,AppleClang>,$<CONFIG:Debug>>:-fno-omit-frame-pointer>"
    "$<$<AND:$<CXX_COMPILER_ID:GNU,Clang,AppleClang>,$<CONFIG:Release>,$<BOOL:${QDCG_WERROR}>>:-Werror>"
)

add_library(qdcg-release-link-flags INTERFACE)

if(QDCG_STATIC_RELEASE AND NOT MSVC AND NOT APPLE)
    target_link_options(qdcg-release-link-flags INTERFACE
        "$<$<AND:$<CONFIG:Release>,$<CXX_COMPILER_ID:GNU,Clang>>:-static-libstdc++;-static-libgcc>"
    )
endif()

if(CMAKE_BUILD_TYPE STREQUAL "Release")
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
else()
    set(BUILD_SHARED_LIBS ON CACHE BOOL "" FORCE)
endif()

# dependencies

find_package(absl CONFIG QUIET)

set(protobuf_MODULE_COMPATIBLE ON)
find_package(Protobuf CONFIG QUIET)
if(NOT Protobuf_FOUND)
    find_package(Protobuf REQUIRED)
endif()

find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)

include(FetchContent)

FetchContent_Declare(json
    URL https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz
    URL_HASH SHA256=42f6e95cad6ec532fd372391373363b62a14af6d771056dbfc86160e6dfff7aa
    FIND_PACKAGE_ARGS 3.12.0 NAMES nlohmann_json
    SYSTEM
)
FetchContent_MakeAvailable(json)

FetchContent_Declare(tree-sitter
    GIT_REPOSITORY https://github.com/tree-sitter/tree-sitter.git
    GIT_TAG        v0.27.2
    GIT_SHALLOW    TRUE
    SYSTEM
)
FetchContent_MakeAvailable(tree-sitter)

FetchContent_Declare(tree-sitter-python
    GIT_REPOSITORY https://github.com/tree-sitter/tree-sitter-python.git
    GIT_TAG        v0.25.0
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  qdcg-no-build
    SYSTEM
)
FetchContent_MakeAvailable(tree-sitter-python)

set(QDCG_TS_PYTHON_DIR "${tree-sitter-python_SOURCE_DIR}")

FetchContent_Declare(tree-sitter-javascript
    GIT_REPOSITORY https://github.com/tree-sitter/tree-sitter-javascript.git
    GIT_TAG        v0.25.0
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  qdcg-no-build
    SYSTEM
)
FetchContent_MakeAvailable(tree-sitter-javascript)

set(QDCG_TS_JAVASCRIPT_DIR "${tree-sitter-javascript_SOURCE_DIR}")

add_library(tree-sitter-python
    ${QDCG_TS_PYTHON_DIR}/src/parser.c
    ${QDCG_TS_PYTHON_DIR}/src/scanner.c
)

target_include_directories(tree-sitter-python
    SYSTEM PRIVATE
        ${QDCG_TS_PYTHON_DIR}/src
    SYSTEM INTERFACE
        ${QDCG_TS_PYTHON_DIR}/bindings/c
)

target_compile_definitions(tree-sitter-python PRIVATE
    $<$<CONFIG:Debug>:TREE_SITTER_DEBUG>
)

set_target_properties(tree-sitter-python PROPERTIES
    C_STANDARD 11
    POSITION_INDEPENDENT_CODE ON
    DEFINE_SYMBOL ""
)

add_library(tree-sitter-javascript
    ${QDCG_TS_JAVASCRIPT_DIR}/src/parser.c
    ${QDCG_TS_JAVASCRIPT_DIR}/src/scanner.c
)

target_include_directories(tree-sitter-javascript
    SYSTEM PRIVATE
        ${QDCG_TS_JAVASCRIPT_DIR}/src
    SYSTEM INTERFACE
        ${QDCG_TS_JAVASCRIPT_DIR}/bindings/c
)

target_compile_definitions(tree-sitter-javascript PRIVATE
    $<$<CONFIG:Debug>:TREE_SITTER_DEBUG>
)

set_target_properties(tree-sitter-javascript PROPERTIES
    C_STANDARD 11
    POSITION_INDEPENDENT_CODE ON
    DEFINE_SYMBOL ""
)


FetchContent_Declare(asio
    URL https://github.com/chriskohlhoff/asio/archive/refs/tags/asio-1-38-2.tar.gz
    URL_HASH SHA256=9f2648fa483e58a6bf848d970ee0ea650ca19ed7769dfa520ed4f7b8d27af1db
    SYSTEM
)
FetchContent_MakeAvailable(asio)

add_library(asio_lib INTERFACE)
target_include_directories(asio_lib SYSTEM INTERFACE "${asio_SOURCE_DIR}/include")
target_compile_definitions(asio_lib INTERFACE ASIO_STANDALONE)

target_link_libraries(asio_lib INTERFACE Threads::Threads)
if(WIN32)
    target_link_libraries(asio_lib INTERFACE ws2_32 wsock32)
endif()

if(QDCG_BUILD_TESTS)
    FetchContent_Declare(doctest
        GIT_REPOSITORY https://github.com/doctest/doctest.git
        GIT_TAG        v2.5.3
        GIT_SHALLOW    TRUE
        FIND_PACKAGE_ARGS NAMES doctest
        SYSTEM
    )
    FetchContent_MakeAvailable(doctest)
endif()

# protobuf schemas

set(PROTO_SRC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/proto)
set(QDCG_GENERATED_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)

protobuf_generate(
    LANGUAGE cpp
    IMPORT_DIRS ${PROTO_SRC_DIR}
    PROTOC_OUT_DIR ${QDCG_GENERATED_DIR}
    PROTOS ${PROTO_SRC_DIR}/qdcg.proto
    OUT_VAR QDCG_PROTO_SRCS
)

# core library

file(GLOB_RECURSE QDCG_CORE_SRCS CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/cpp/src/core/*.cpp
)

add_library(qdcg-core STATIC
    ${QDCG_CORE_SRCS}
    ${QDCG_PROTO_SRCS}
)

target_compile_features(qdcg-core PUBLIC cxx_std_23)

target_include_directories(qdcg-core
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/cpp/include
    PRIVATE
        ${QDCG_GENERATED_DIR}
        ${PROTO_SRC_DIR}
)

target_link_libraries(qdcg-core
    PUBLIC
        protobuf::libprotobuf
        nlohmann_json::nlohmann_json
        tree-sitter
        tree-sitter-python
        tree-sitter-javascript

    PRIVATE
        OpenSSL::Crypto
        Threads::Threads
        asio_lib
)

foreach(_qdcg_absl_target IN ITEMS absl::log absl::check)
    if(TARGET ${_qdcg_absl_target})
        target_link_libraries(qdcg-core PRIVATE ${_qdcg_absl_target})
    endif()
endforeach()
unset(_qdcg_absl_target)

# executables

add_executable(qdcg-index cpp/apps/index.cpp)
target_link_libraries(qdcg-index PRIVATE qdcg-core)

add_executable(qdcg-query cpp/apps/query.cpp)
target_link_libraries(qdcg-query PRIVATE qdcg-core)

add_executable(qdcg-worker cpp/apps/worker.cpp)
target_link_libraries(qdcg-worker PRIVATE qdcg-core asio_lib)

# tests

if(QDCG_BUILD_TESTS)
    enable_testing()

    file(GLOB_RECURSE QDCG_TEST_SRCS CONFIGURE_DEPENDS
        ${CMAKE_CURRENT_SOURCE_DIR}/cpp/tests/*.cpp
    )

    add_executable(qdcg-tests ${QDCG_TEST_SRCS})
    target_link_libraries(qdcg-tests PRIVATE qdcg-core doctest::doctest asio_lib)

    target_include_directories(qdcg-tests
        PUBLIC
            ${CMAKE_CURRENT_SOURCE_DIR}/cpp/include
        PRIVATE
            ${QDCG_GENERATED_DIR}
            ${PROTO_SRC_DIR}
    )

    if(doctest_SOURCE_DIR)
        include(${doctest_SOURCE_DIR}/scripts/cmake/doctest.cmake)
    else()
        include(doctest)
    endif()
    doctest_discover_tests(qdcg-tests PROPERTIES TIMEOUT 120)
endif()

# shared flags

set(QDCG_ALL_TARGETS qdcg-core qdcg-index qdcg-query qdcg-worker)
set(QDCG_EXECUTABLES qdcg-index qdcg-query qdcg-worker)
if(QDCG_BUILD_TESTS)
    list(APPEND QDCG_ALL_TARGETS qdcg-tests)
    list(APPEND QDCG_EXECUTABLES qdcg-tests)
endif()

foreach(_qdcg_target IN LISTS QDCG_ALL_TARGETS)
    target_link_libraries(${_qdcg_target} PRIVATE qdcg-compile-flags)
endforeach()

foreach(_qdcg_target IN LISTS QDCG_EXECUTABLES)
    target_link_libraries(${_qdcg_target} PRIVATE qdcg-release-link-flags)
endforeach()
unset(_qdcg_target)

install(TARGETS qdcg-query qdcg-worker
    DESTINATION qdcg/bin
    COMPONENT qdcg-binaries
)

install(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/skill/
    DESTINATION qdcg/skill
    COMPONENT qdcg-skill
)
