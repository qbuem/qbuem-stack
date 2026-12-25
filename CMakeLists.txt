cmake_minimum_required(VERSION 3.20)

file(STRINGS include/qbuem/version.hpp _version REGEX "define QBUEM_VERSION_STRING")
string(REGEX MATCH "[0-9]+\\.[0-9]+\\.[0-9]+" _version "${_version}")
project(qbuem-stack
    VERSION ${_version}
    LANGUAGES CXX
    DESCRIPTION "C++23 coroutine framework: reactors, HTTP/1.1, HTTP/2, WebSocket, gRPC, pipelines, shared memory"
    HOMEPAGE_URL "https://github.com/qbuem/qbuem-stack"
)

if(WIN32)
    message(FATAL_ERROR "qbuem-stack needs a POSIX system: Linux, macOS or BSD.")
endif()

# Without a build type compilers do not optimize, and everything here is several times as slow.
get_property(_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(PROJECT_IS_TOP_LEVEL AND NOT _multi_config AND NOT CMAKE_BUILD_TYPE)
    message(STATUS "[qbuem-stack] No CMAKE_BUILD_TYPE given: Release")
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Type of the build" FORCE)
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT DEFINED CMAKE_POSITION_INDEPENDENT_CODE)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON) # so that it can become part of a shared library
endif()

include(CMakePackageConfigHelpers)
include(CheckCXXCompilerFlag)
include(FetchContent)
include(GNUInstallDirs)

# ── Options ──────────────────────────────────────────────────────────────────
# A project that adds this one with add_subdirectory() or FetchContent only wants the libraries.
if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
    set(QBUEM_TOP_LEVEL ON)
else()
    set(QBUEM_TOP_LEVEL OFF)
endif()

option(QBUEM_BUILD_TESTS    "Build the tests"           ${QBUEM_TOP_LEVEL})
option(QBUEM_BUILD_EXAMPLES "Build the examples"        ${QBUEM_TOP_LEVEL})
option(QBUEM_BUILD_BENCH    "Build the benchmarks"      ${QBUEM_TOP_LEVEL})
option(QBUEM_INSTALL        "Generate install rules"    ${QBUEM_TOP_LEVEL})
option(QBUEM_WERROR         "Treat warnings as errors"  OFF)
option(QBUEM_IOURING        "Linux: add the io_uring reactor if liburing is there" ON)
set(QBUEM_JSON_TAG "v2.0.0" CACHE STRING "qbuem-json, for tests, examples and benchmarks only")

option(QBUEM_ENABLE_LTO "Link-time optimization of the libraries" OFF)
if(QBUEM_ENABLE_LTO)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT QBUEM_IPO_SUPPORTED OUTPUT _qbuem_ipo)
    if(NOT QBUEM_IPO_SUPPORTED)
        message(WARNING "[qbuem-stack] LTO is not supported here: ${_qbuem_ipo}")
    endif()
endif()

# ── PGO (Profile-Guided Optimization) ───────────────────────────────────────
# Usage:
#   Pass 1 (instrumented):  cmake -DQBUEM_PGO_GENERATE=ON ..  && make && ./bench/bench_throughput ...
#   Pass 2 (optimized):     cmake -DQBUEM_PGO_USE=ON      ..  && make
option(QBUEM_PGO_GENERATE "Build instrumented binary for PGO profiling" OFF)
option(QBUEM_PGO_USE      "Build optimized binary using PGO profile"    OFF)

if(QBUEM_PGO_GENERATE AND QBUEM_PGO_USE)
  message(FATAL_ERROR "QBUEM_PGO_GENERATE and QBUEM_PGO_USE are mutually exclusive")
endif()

if(QBUEM_PGO_GENERATE)
  message(STATUS "[qbuem-stack] PGO: instrumented build (pass 1)")
  add_compile_options(-fprofile-generate=${CMAKE_BINARY_DIR}/pgo-data)
  add_link_options(-fprofile-generate=${CMAKE_BINARY_DIR}/pgo-data)
endif()

if(QBUEM_PGO_USE)
  if(NOT EXISTS "${CMAKE_BINARY_DIR}/pgo-data")
    message(WARNING "[qbuem-stack] PGO: pgo-data directory not found — run pass 1 first")
  else()
    message(STATUS "[qbuem-stack] PGO: optimized build (pass 2, data=${CMAKE_BINARY_DIR}/pgo-data)")
    add_compile_options(-fprofile-use=${CMAKE_BINARY_DIR}/pgo-data -fprofile-correction)
    add_link_options(-fprofile-use=${CMAKE_BINARY_DIR}/pgo-data)
  endif()
endif()

# ── Sanitizers ───────────────────────────────────────────────────────────────
# cmake -DQBUEM_SANITIZE=asan   (ASan + UBSan + LSan)
# cmake -DQBUEM_SANITIZE=tsan   (TSan)
# cmake -DQBUEM_SANITIZE=msan   (MSan, clang only)
# ASan and TSan cannot be used simultaneously.
set(QBUEM_SANITIZE "" CACHE STRING "Sanitizer preset: asan | tsan | msan")

if(QBUEM_SANITIZE STREQUAL "asan")
    message(STATUS "[qbuem-stack] Sanitizer: ASan + UBSan + LeakSanitizer")
    add_compile_options(
        -fsanitize=address,undefined
        -fno-omit-frame-pointer
        -g -O1
        -fno-optimize-sibling-calls
        -DQBUEM_SANITIZE_ASAN=1
    )
    add_link_options(-fsanitize=address,undefined)
elseif(QBUEM_SANITIZE STREQUAL "tsan")
    message(STATUS "[qbuem-stack] Sanitizer: TSan")
    add_compile_options(
        -fsanitize=thread
        -fno-omit-frame-pointer
        -g -O1
        -DQBUEM_SANITIZE_TSAN=1
    )
    add_link_options(-fsanitize=thread)
elseif(QBUEM_SANITIZE STREQUAL "msan")
    message(STATUS "[qbuem-stack] Sanitizer: MSan (clang only)")
    add_compile_options(
        -fsanitize=memory
        -fno-omit-frame-pointer
        -g -O1
        -DQBUEM_SANITIZE_MSAN=1
    )
    add_link_options(-fsanitize=memory)
endif()

# ── Coverage (gcov/lcov) ──────────────────────────────────────────────────────
# cmake -DQBUEM_COVERAGE=ON
option(QBUEM_COVERAGE "Enable gcov coverage instrumentation" OFF)

if(QBUEM_COVERAGE)
    message(STATUS "[qbuem-stack] Coverage: gcov/lcov enabled")
    add_compile_options(-g -O0 --coverage -fprofile-arcs -ftest-coverage)
    add_link_options(--coverage)
endif()

# ── Hardware crypto ──────────────────────────────────────────────────────────
# The crypto headers use SHA-2 and AES instructions if the compiler may emit them. With this
# option it may, here and in everything that links to the libraries: the programs then only run
# on processors like that of the machine they were built on.
option(QBUEM_ENABLE_NATIVE_CRYPTO "Use the SHA-2 and AES instructions of this machine" OFF)
set(QBUEM_NATIVE_CRYPTO_FLAGS "")
if(QBUEM_ENABLE_NATIVE_CRYPTO)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64|ARM64")
        set(_qbuem_candidates "-march=native+crypto" "-mcpu=native" "-march=armv8.2-a+crypto")
    else()
        set(_qbuem_candidates "-march=native")
    endif()
    foreach(_flag IN LISTS _qbuem_candidates)
        string(MAKE_C_IDENTIFIER "QBUEM_HAS_${_flag}" _id)
        check_cxx_compiler_flag("${_flag}" ${_id})
        if(${_id})
            set(QBUEM_NATIVE_CRYPTO_FLAGS "${_flag}")
            break()
        endif()
    endforeach()
    if(QBUEM_NATIVE_CRYPTO_FLAGS)
        message(STATUS "[qbuem-stack] Native crypto: ${QBUEM_NATIVE_CRYPTO_FLAGS}")
    else()
        message(WARNING "[qbuem-stack] QBUEM_ENABLE_NATIVE_CRYPTO: the compiler takes none of ${_qbuem_candidates}")
    endif()
endif()

# ── Modules ──────────────────────────────────────────────────────────────────
# qbuem_module(<name> [SOURCES <file>...] [DEPS <module or library>...])
#
# Makes the target qbuem_<name>, known to users as qbuem-stack::<name>, with or without
# installation. Without sources it consists of headers only.
# Shared libraries are installed side by side and find each other wherever that is.
if(APPLE)
    set(QBUEM_RPATH "@loader_path")
else()
    set(QBUEM_RPATH "$ORIGIN")
endif()

set(QBUEM_MODULES "")
function(qbuem_module name)
    cmake_parse_arguments(ARG "" "" "SOURCES;DEPS" ${ARGN})
    if(name STREQUAL "qbuem")
        set(target qbuem)
    else()
        string(REPLACE "-" "_" target "qbuem_${name}")
    endif()
    if(ARG_SOURCES)
        set(scope PUBLIC)
        add_library(${target} ${ARG_SOURCES})
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic $<$<BOOL:${QBUEM_WERROR}>:-Werror>)
        set_target_properties(${target} PROPERTIES
            VERSION ${PROJECT_VERSION} SOVERSION ${PROJECT_VERSION_MAJOR}
            INSTALL_RPATH "${QBUEM_RPATH}"
            INTERPROCEDURAL_OPTIMIZATION $<BOOL:${QBUEM_IPO_SUPPORTED}>)
    else()
        set(scope INTERFACE)
        add_library(${target} INTERFACE)
    endif()
    add_library(qbuem-stack::${name} ALIAS ${target})
    set_target_properties(${target} PROPERTIES EXPORT_NAME ${name})
    target_include_directories(${target} ${scope}
        $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
    target_compile_features(${target} ${scope} cxx_std_23)
    foreach(dep IN LISTS ARG_DEPS)
        if(TARGET qbuem-stack::${dep})
            string(REPLACE "-" "_" dep "qbuem_${dep}")
            string(REPLACE "qbuem_qbuem" "qbuem" dep "${dep}")
        endif()
        target_link_libraries(${target} ${scope} ${dep})
    endforeach()
    set(QBUEM_MODULES ${QBUEM_MODULES} ${target} PARENT_SCOPE)
endfunction()

# Foundations
qbuem_module(result)
# libc++ has std::jthread and std::stop_token only behind this flag.
check_cxx_compiler_flag(-fexperimental-library QBUEM_HAS_EXPERIMENTAL_LIBRARY)
if(QBUEM_HAS_EXPERIMENTAL_LIBRARY)
    target_compile_options(qbuem_result INTERFACE $<$<CXX_COMPILER_ID:Clang,AppleClang>:-fexperimental-library>)
    target_link_options(qbuem_result INTERFACE $<$<CXX_COMPILER_ID:Clang,AppleClang>:-fexperimental-library>)
endif()
qbuem_module(arena  DEPS result)
qbuem_module(crypto DEPS result)
target_compile_options(qbuem_crypto INTERFACE ${QBUEM_NATIVE_CRYPTO_FLAGS})
qbuem_module(task   DEPS result)
qbuem_module(buf    DEPS result)

# The reactors: kqueue, or epoll and maybe io_uring
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)
set(_reactor src/core/reactor.cpp src/core/reactor_base.cpp src/core/dispatcher.cpp)
set(QBUEM_HAS_IOURING OFF)
if(CMAKE_SYSTEM_NAME MATCHES "Linux|Android")
    list(APPEND _reactor src/core/epoll_reactor.cpp)
    if(QBUEM_IOURING)
        find_path(LIBURING_INCLUDE_DIR liburing.h)
        find_library(LIBURING_LIB NAMES uring)
        if(LIBURING_INCLUDE_DIR AND LIBURING_LIB)
            set(QBUEM_HAS_IOURING ON)
            list(APPEND _reactor src/core/io_uring_reactor.cpp)
        endif()
    endif()
    message(STATUS "[qbuem-stack] Reactors: epoll, io_uring: ${QBUEM_HAS_IOURING}")
else()
    list(APPEND _reactor src/core/kqueue_reactor.cpp)
endif()
qbuem_module(reactor SOURCES ${_reactor} DEPS task arena crypto Threads::Threads)
if(QBUEM_HAS_IOURING)
    target_compile_definitions(qbuem_reactor PUBLIC QBUEM_HAS_IOURING)
    target_include_directories(qbuem_reactor PRIVATE ${LIBURING_INCLUDE_DIR})
    # By name in the installed package: there the library may be somewhere else.
    target_link_libraries(qbuem_reactor PUBLIC $<BUILD_INTERFACE:${LIBURING_LIB}> $<INSTALL_INTERFACE:uring>)
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(qbuem_reactor PUBLIC rt) # shm_open() with glibc before 2.34
endif()

# Sockets, files, codecs
qbuem_module(net         DEPS reactor buf)
qbuem_module(io          DEPS reactor buf net)
qbuem_module(transport   DEPS net)
qbuem_module(codec       DEPS buf)
qbuem_module(server-base DEPS net transport codec)

# Pipelines
qbuem_module(context        DEPS task)
qbuem_module(channel        DEPS reactor context)
qbuem_module(pipeline       DEPS channel)
qbuem_module(pipeline-graph DEPS pipeline)
qbuem_module(resilience     DEPS pipeline)
qbuem_module(tracing        DEPS channel crypto)
qbuem_module(metrics        DEPS pipeline)

# HTTP: parser, router, request and response, HPACK, the HTTP/2 protocol
qbuem_module(http
    SOURCES src/http/parser.cpp src/http/request.cpp src/http/response.cpp src/http/router.cpp
            src/http/hpack.cpp src/http/http2.cpp src/http/url.cpp src/http/fetch.cpp
    DEPS reactor net io pipeline tracing)

# App and everything else
qbuem_module(qbuem
    SOURCES src/qbuem_stack.cpp src/http/server.cpp
    DEPS http server-base pipeline-graph resilience metrics)

# ── TLS for clients: the only part that needs another library, so it is on its own ───────────────
# OFF if OpenSSL is not there. Nothing else changes with it.
find_package(OpenSSL 3.0 QUIET)
option(QBUEM_TLS "Add qbuem-stack::tls, TLS for clients with OpenSSL" ${OPENSSL_FOUND})
if(QBUEM_TLS)
    find_package(OpenSSL 3.0 REQUIRED)
    qbuem_module(tls DEPS net OpenSSL::SSL OpenSSL::Crypto)
    target_include_directories(qbuem_tls INTERFACE $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/tls/include>)
endif()
message(STATUS "[qbuem-stack] TLS for clients: ${QBUEM_TLS}")

# ── Neural networks on CPU, GPU and NPU: on its own because of the frameworks of macOS ────────────
set(_accel src/accel/accel.cpp src/accel/cpu.cpp src/accel/engine.cpp src/accel/mlmodel.cpp src/accel/results.cpp)
if(APPLE)
    enable_language(OBJCXX)
    list(APPEND _accel src/accel/metal.mm src/accel/coreml.mm)
    set_source_files_properties(src/accel/metal.mm src/accel/coreml.mm PROPERTIES COMPILE_OPTIONS -fobjc-arc)
endif()
qbuem_module(accel SOURCES ${_accel} DEPS reactor)
if(APPLE)
    set_target_properties(qbuem_accel PROPERTIES OBJCXX_STANDARD 23 OBJCXX_STANDARD_REQUIRED ON)
    target_link_libraries(qbuem_accel PRIVATE "-framework Foundation" "-framework Metal"
        "-framework MetalPerformanceShaders" "-framework MetalPerformanceShadersGraph" "-framework CoreML" "-framework CoreVideo")
endif()

# ── Pictures from cameras, files and other processes ─────────────────────────────────────────────
set(_video src/video/codec.cpp src/video/control.cpp src/video/file.cpp src/video/filter.cpp src/video/frame.cpp src/video/jpeg.cpp src/video/live.cpp
           src/video/mp4.cpp src/video/open.cpp src/video/record.cpp src/video/shared.cpp src/video/shared_live.cpp src/video/stream.cpp src/video/v4l2.cpp)
if(APPLE)
    list(APPEND _video src/video/camera.mm src/video/toolbox.mm src/video/movie.mm)
    set_source_files_properties(src/video/camera.mm src/video/toolbox.mm src/video/movie.mm PROPERTIES COMPILE_OPTIONS -fobjc-arc)
endif()
qbuem_module(video SOURCES ${_video} DEPS pipeline)
if(QBUEM_SANITIZE STREQUAL "tsan" AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(qbuem_video PRIVATE -Wno-tsan) # it does not know fences, and says so for each
endif()
if(APPLE)
    set_target_properties(qbuem_video PROPERTIES OBJCXX_STANDARD 23 OBJCXX_STANDARD_REQUIRED ON)
    target_link_libraries(qbuem_video PRIVATE "-framework Foundation" "-framework AVFoundation"
        "-framework CoreMedia" "-framework CoreVideo" "-framework VideoToolbox")
endif()

# Things in pictures, with neural networks.
qbuem_module(video-detect SOURCES src/video/detect.cpp DEPS video accel)

# More codecs and network cameras. Only if asked for: it needs FFmpeg, and has its licence.
option(QBUEM_FFMPEG "Add qbuem-stack::video-ffmpeg, more codecs and sources for video with FFmpeg" OFF)
if(QBUEM_FFMPEG)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(QBUEM_AV REQUIRED IMPORTED_TARGET GLOBAL libavcodec>=59.37 libavformat libavutil libswscale)
    qbuem_module(video-ffmpeg SOURCES ffmpeg/src/ffmpeg.cpp DEPS video)
    target_include_directories(qbuem_video_ffmpeg PUBLIC $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/ffmpeg/include> PRIVATE src/video)
    target_link_libraries(qbuem_video_ffmpeg PRIVATE PkgConfig::QBUEM_AV)
endif()

# Neural networks in .onnx files. Only if asked for: it needs ONNX Runtime, 1.24 or later.
option(QBUEM_ONNX "Add qbuem-stack::accel-onnx, neural networks from .onnx files with ONNX Runtime" OFF)
if(QBUEM_ONNX)
    list(APPEND CMAKE_MODULE_PATH ${PROJECT_SOURCE_DIR}/cmake)
    find_package(OnnxRuntime 1.24 REQUIRED)
    qbuem_module(accel-onnx SOURCES onnx/src/onnx.cpp DEPS accel)
    target_include_directories(qbuem_accel_onnx PUBLIC $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/onnx/include> PRIVATE src/accel)
    target_link_libraries(qbuem_accel_onnx PRIVATE OnnxRuntime::OnnxRuntime)
endif()

# What needs an App. All of it is in the headers.
qbuem_module(video-web   DEPS video qbuem)
qbuem_module(http-server DEPS qbuem)
qbuem_module(ws          DEPS qbuem)
qbuem_module(http2       DEPS qbuem)
qbuem_module(grpc        DEPS qbuem)

# Names of earlier versions
qbuem_module(core  DEPS reactor)
qbuem_module(stack DEPS qbuem)

# ── Installation ─────────────────────────────────────────────────────────────
if(QBUEM_INSTALL)
    set(_package ${CMAKE_INSTALL_LIBDIR}/cmake/qbuem-stack)
    install(TARGETS ${QBUEM_MODULES} EXPORT qbuem-stack-targets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    install(DIRECTORY include/qbuem DESTINATION ${CMAKE_INSTALL_INCLUDEDIR} FILES_MATCHING PATTERN "*.hpp")
    if(QBUEM_TLS)
        install(DIRECTORY tls/include/qbuem DESTINATION ${CMAKE_INSTALL_INCLUDEDIR} FILES_MATCHING PATTERN "*.hpp")
    endif()
    if(QBUEM_FFMPEG)
        install(DIRECTORY ffmpeg/include/qbuem DESTINATION ${CMAKE_INSTALL_INCLUDEDIR} FILES_MATCHING PATTERN "*.hpp")
    endif()
    if(QBUEM_ONNX)
        install(DIRECTORY onnx/include/qbuem DESTINATION ${CMAKE_INSTALL_INCLUDEDIR} FILES_MATCHING PATTERN "*.hpp")
        install(FILES cmake/FindOnnxRuntime.cmake DESTINATION ${_package})
    endif()
    install(FILES LICENSE DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/qbuem-stack)
    install(EXPORT qbuem-stack-targets NAMESPACE qbuem-stack:: DESTINATION ${_package})
    configure_package_config_file(cmake/qbuem-stack-config.cmake.in
        ${CMAKE_CURRENT_BINARY_DIR}/qbuem-stack-config.cmake INSTALL_DESTINATION ${_package})
    write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/qbuem-stack-config-version.cmake
        VERSION ${PROJECT_VERSION} COMPATIBILITY SameMajorVersion)
    install(FILES
        ${CMAKE_CURRENT_BINARY_DIR}/qbuem-stack-config.cmake
        ${CMAKE_CURRENT_BINARY_DIR}/qbuem-stack-config-version.cmake
        DESTINATION ${_package})
endif()

# ── Tests, benchmarks, examples ──────────────────────────────────────────────
if((QBUEM_BUILD_TESTS OR QBUEM_BUILD_EXAMPLES OR QBUEM_BUILD_BENCH) AND NOT TARGET qbuem_json::qbuem_json)
    # Only its headers: its own CMakeLists.txt would add itself to our installation.
    FetchContent_Declare(qbuem_json
        GIT_REPOSITORY https://github.com/qbuem/qbuem-json.git
        GIT_TAG        ${QBUEM_JSON_TAG}
        SOURCE_SUBDIR  include/headers-only)
    FetchContent_MakeAvailable(qbuem_json)
    add_library(qbuem_json::qbuem_json INTERFACE IMPORTED GLOBAL)
    target_include_directories(qbuem_json::qbuem_json INTERFACE ${qbuem_json_SOURCE_DIR}/include)
endif()

if(QBUEM_BUILD_TESTS)
    enable_testing()
    FetchContent_Declare(googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG        v1.14.0
    )
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googletest)
    add_subdirectory(tests)
endif()

if(QBUEM_BUILD_BENCH)
    add_subdirectory(bench)
endif()

if(QBUEM_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()
