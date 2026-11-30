cmake_minimum_required(VERSION 3.25)
project(qdcg LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_COLOR_DIAGNOSTICS ON)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

if(NOT DEFINED QDCG_BUILD_TESTS)
    if(CMAKE_BUILD_TYPE STREQUAL "Debug")
        set(QDCG_BUILD_TESTS ON CACHE BOOL "Build unit tests" FORCE)
    else()
        set(QDCG_BUILD_TESTS OFF CACHE BOOL "Build unit tests" FORCE)
    endif()
endif()

# packages

find_package(absl  REQUIRED)
find_package(Protobuf REQUIRED)
find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)

include(FetchContent)

FetchContent_Declare(simdjson
    GIT_REPOSITORY https://github.com/simdjson/simdjson.git
    GIT_TAG        v5.3.0
    GIT_SHALLOW    TRUE
)

set(BUILD_SHARED_LIBS         OFF CACHE BOOL "" FORCE)
set(SIMDJSON_DEVELOPER_MODE   OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(simdjson)

FetchContent_Declare(tree-sitter
    GIT_REPOSITORY https://github.com/tree-sitter/tree-sitter.git
    GIT_TAG        v0.27.2
    GIT_SHALLOW    TRUE
)
FetchContent_MakeAvailable(tree-sitter)

FetchContent_Declare(tree-sitter-python
    GIT_REPOSITORY https://github.com/tree-sitter/tree-sitter-python.git
    GIT_TAG        v0.25.0
    GIT_SHALLOW    TRUE
)
FetchContent_MakeAvailable(tree-sitter-python)

if(QDCG_BUILD_TESTS)
    FetchContent_Declare(doctest
        GIT_REPOSITORY https://github.com/doctest/doctest.git
        GIT_TAG        v2.5.3
        GIT_SHALLOW    TRUE
    )
    FetchContent_MakeAvailable(doctest)
endif()

# protobufs

set(QDCG_PROTO_DIR  ${CMAKE_CURRENT_SOURCE_DIR}/proto)
set(QDCG_PROTO_SRC  ${CMAKE_CURRENT_BINARY_DIR}/generated/qdcg.pb.cc)
set(QDCG_PROTO_HDR  ${CMAKE_CURRENT_BINARY_DIR}/generated/qdcg.pb.h)

protobuf_generate(
    LANGUAGE cpp
    IMPORT_DIRS ${QDCG_PROTO_DIR}
    PROTOC_OUT_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated
    PROTOS ${QDCG_PROTO_DIR}/qdcg.proto
    OUT_VAR QDCG_PROTO_GENERATED_SRCS
)

add_custom_target(qdcg_proto_gen DEPENDS ${QDCG_PROTO_SRC} ${QDCG_PROTO_HDR})

# core library

file(GLOB_RECURSE QDCG_CORE_SRCS CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/cpp/src/core/*.cpp
)

add_library(qdcg-core STATIC
    ${QDCG_CORE_SRCS}
    ${QDCG_PROTO_GENERATED_SRCS}
)

add_dependencies(qdcg-core qdcg_proto_gen)

target_include_directories(qdcg-core
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/cpp/include
    PRIVATE
        ${CMAKE_CURRENT_BINARY_DIR}/generated
        ${QDCG_PROTO_DIR}
)

target_link_libraries(qdcg-core
    PUBLIC
        protobuf::libprotobuf

        simdjson::simdjson

        Threads::Threads

        OpenSSL::Crypto

        tree-sitter
        tree-sitter-python

    PRIVATE
        absl::log
        absl::check
)

target_compile_options(qdcg-core PRIVATE
    $<$<AND:$<CONFIG:Debug>,$<CXX_COMPILER_ID:GNU,Clang>>:
        -O0 -g3 -fno-omit-frame-pointer -fno-inline-functions>

    $<$<AND:$<CONFIG:Release>,$<CXX_COMPILER_ID:GNU,Clang>>:
        -O2 -g0>

    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic>
  )

# index executable

add_executable(qdcg-index cpp/apps/index.cpp)

target_link_libraries(qdcg-index PRIVATE qdcg-core)

target_compile_options(qdcg-index PRIVATE
    $<$<AND:$<CONFIG:Debug>,$<CXX_COMPILER_ID:GNU,Clang>>:
        -O0 -g3 -fno-omit-frame-pointer -fno-inline-functions>

    $<$<AND:$<CONFIG:Release>,$<CXX_COMPILER_ID:GNU,Clang>>:
        -O2 -g0>

    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic>
  )

# tests

if(QDCG_BUILD_TESTS)
    enable_testing()

    file(GLOB_RECURSE QDCG_TEST_SRCS CONFIGURE_DEPENDS
        ${CMAKE_CURRENT_SOURCE_DIR}/cpp/tests/*.cpp
    )

    add_executable(qdcg-tests ${QDCG_TEST_SRCS})
    target_link_libraries(qdcg-tests PRIVATE qdcg-core doctest::doctest)

    target_compile_options(qdcg-tests PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang>:-O0 -g3 -fno-omit-frame-pointer -fno-inline-functions>
        $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic>
    )

    target_include_directories(qdcg-tests
        PUBLIC
            ${CMAKE_CURRENT_SOURCE_DIR}/cpp/include
        PRIVATE
            ${CMAKE_CURRENT_BINARY_DIR}/generated
            ${QDCG_PROTO_DIR}
    )

    include(${doctest_SOURCE_DIR}/scripts/cmake/doctest.cmake)
    doctest_discover_tests(qdcg-tests)
endif()
