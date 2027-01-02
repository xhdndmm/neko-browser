# =============================================================================
# neko-browser
#
# A from-scratch, cross-platform browser engine and browser application.
# Primary language: C++20.
#
# Phase 0: Project bootstrap.  This build file only wires up the build
# infrastructure; browser functionality arrives in later phases.
# =============================================================================

cmake_minimum_required(VERSION 3.24)

# -----------------------------------------------------------------------------
# Platform version baselines (see BUILDING.md "最低操作系统版本")
# -----------------------------------------------------------------------------
# macOS: declare the deployment target *before* project() so every target the
# build creates records it as LC_BUILD_VERSION minos.  Default: macOS 13.3 --
# higher than Qt 6.8's own 13.0 baseline, because libc++ implements std::format's
# floating-point path with std::to_chars<float/double/long double>, which Apple
# only provides from macOS 13.3.  The type-erased argument visitor instantiates
# that path for *every* std::format call (even with no floating-point
# arguments), so the logging subsystem -- and every NEKO_LOGF user -- needs the
# 13.3 floor to compile.
if(APPLE AND NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET)
  set(CMAKE_OSX_DEPLOYMENT_TARGET
      "13.3"
      CACHE STRING
      "Minimum macOS version (libc++ <format> baseline; see BUILDING.md)")
endif()

# Reject an overridden floor below 13.3 early: the build would otherwise stop
# deep inside libc++ with "'to_chars' is unavailable: introduced in macOS 13.3"
# while compiling src/base/src/logging.cpp.
if(APPLE AND (NOT CMAKE_OSX_DEPLOYMENT_TARGET
              OR CMAKE_OSX_DEPLOYMENT_TARGET VERSION_LESS "13.3"))
  message(FATAL_ERROR
    "neko-browser requires macOS 13.3 or newer "
    "(CMAKE_OSX_DEPLOYMENT_TARGET is '${CMAKE_OSX_DEPLOYMENT_TARGET}'): "
    "libc++ <format> uses the floating-point std::to_chars entry point "
    "introduced in macOS 13.3. See BUILDING.md.")
endif()

project(
  neko-browser
  VERSION 0.1.0
  DESCRIPTION "A from-scratch, cross-platform browser engine and browser application"
  HOMEPAGE_URL "https://github.com/xhdndmm/neko-browser"
  LANGUAGES CXX C
)

# Windows: pin the API floor to Windows 10 1809 (0x0A00 / build 17763), the
# oldest Windows Qt 6.8 supports.  Declaring it keeps the floor from silently
# following the toolchain's SDK default (which may be lower -- MinGW -- or may
# rise with a future SDK), so a newer API cannot slip into a release.  The
# release pipeline additionally verifies the PE import tables (ADR 0019).
if(WIN32)
  add_compile_definitions(_WIN32_WINNT=0x0A00 WINVER=0x0A00)
endif()

# Linux has no artifact-level version field to declare; the compatibility
# contract is the glibc symbol baseline of the build environment, checked by
# tools/check_glibc_baseline.sh (run by the release packaging step) and
# documented in docs/releases/README.md.

# -----------------------------------------------------------------------------
# Build options
# -----------------------------------------------------------------------------
option(NEKO_BUILD_TESTS        "Build the unit / integration test suite" ON)
option(NEKO_WARNINGS_AS_ERRORS "Treat compiler warnings as errors"        OFF)
option(NEKO_ENABLE_LTO         "Enable link-time optimization"            OFF)
option(NEKO_ENABLE_COVERAGE    "Enable code coverage instrumentation"     OFF)
option(NEKO_BUILD_UI           "Build the Qt6 GUI browser"                 ON)
option(NEKO_BUILD_FUZZERS      "Build libFuzzer harnesses (Clang only)"    OFF)

# Semicolon-separated list of sanitizers, e.g. "address;undefined".
# Supported values depend on the compiler (GCC/Clang: address, undefined,
# thread, leak, ...). See docs/development/sanitizers.md.
set(NEKO_SANITIZERS "" CACHE STRING "Sanitizers to enable (e.g. 'address;undefined')")

# -----------------------------------------------------------------------------
# Language & toolchain baseline
# -----------------------------------------------------------------------------
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Pick a sensible default build type for single-config generators.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE "Debug" CACHE STRING "Build type" FORCE)
  set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS Debug Release RelWithDebInfo MinSizeRel)
endif()

# Keep all produced artifacts under a single, predictable location.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

if(NEKO_ENABLE_LTO)
  set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
  set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
endif()

# Prefer our bundled find modules (e.g. cmake/FindWebP.cmake) over CMake's
# built-ins so find_package() behaves the same across CMake versions (some CI
# toolchains ship a CMake older than the one that added FindWebP).
list(PREPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

find_package(Threads REQUIRED)
# Image decoding infrastructure: zlib (inflate for PNG IDAT) and libjpeg
# (baseline JPEG decode).  Both are wrapped behind neko::image's own
# interface; see docs/development/dependency-policy.md.
find_package(ZLIB REQUIRED)
find_package(JPEG REQUIRED)
# Font rasterization: FreeType (FTL license).  Wrapped behind neko::graphics;
# see ADR 0009.
find_package(Freetype REQUIRED)
# Transport security: OpenSSL provides TLS/HTTPS, wrapped behind
# neko::network::TlsSocket.  See docs/development/dependency-policy.md and
# docs/architecture/adr/0010-tls-openssl.md.
find_package(OpenSSL REQUIRED)
# Remaining dependencies, all wrapped behind project interfaces (WebP/AVIF in
# neko::image, FFmpeg in neko::media; see docs/development/dependency-policy.md).
# Discovery is centralised here so that the strict warning configuration can
# treat every third-party include directory consistently (see
# NEKO_THIRD_PARTY_INCLUDE_DIRS below).
find_package(WebP REQUIRED)
find_package(AVIF REQUIRED)
find_package(FFmpeg REQUIRED)
# Profile persistence: SQLite (public domain), wrapped behind neko::storage;
# see docs/architecture/adr/0025-sqlite-storage.md.
find_package(SQLite3 REQUIRED)
# FindSQLite3 only exports SQLite3::SQLite3 from CMake 4.3 onwards; provide
# the alias on older toolchains (Ubuntu 24.04 ships CMake 3.28).
if(NOT TARGET SQLite3::SQLite3)
  add_library(SQLite3::SQLite3 ALIAS SQLite::SQLite3)
endif()

# -----------------------------------------------------------------------------
# Static vcpkg triplets (*-windows-static-md, used by the release pipeline)
# -----------------------------------------------------------------------------
# Static archives carry no link interface: the system libraries that OpenSSL
# and the decompression libraries FreeType was built against must be added to
# the link line explicitly.  Dynamic/import-library builds (every other
# documented configuration, including the local preset builds) need none of
# this, so the block is a no-op there.  FFmpeg is deliberately excluded: it
# stays dynamically linked for LGPL reasons (ADR 0014) and is installed from a
# dynamic triplet during release packaging (ADR 0019).
set(NEKO_VCPKG_STATIC_DEPS OFF)
if(DEFINED VCPKG_TARGET_TRIPLET AND VCPKG_TARGET_TRIPLET MATCHES "static")
  set(NEKO_VCPKG_STATIC_DEPS ON)
endif()

if(NEKO_VCPKG_STATIC_DEPS)
  if(WIN32)
    # OpenSSL's static archives reference Winsock/CNG/crypto APIs directly.
    foreach(_neko_openssl_target OpenSSL::SSL OpenSSL::Crypto)
      set_property(TARGET ${_neko_openssl_target} APPEND PROPERTY
        INTERFACE_LINK_LIBRARIES ws2_32 crypt32 bcrypt user32 advapi32 gdi32)
    endforeach()
  endif()
  # vcpkg's FreeType port is built with its default features (brotli, bzip2,
  # png, zlib); link the matching archives next to it where they exist.
  foreach(_neko_ft_dep IN ITEMS brotlidec brotlicommon bz2 libpng16 zlib)
    find_library(NEKO_FREETYPE_DEP_${_neko_ft_dep} NAMES ${_neko_ft_dep})
    mark_as_advanced(NEKO_FREETYPE_DEP_${_neko_ft_dep})
    if(NEKO_FREETYPE_DEP_${_neko_ft_dep})
      set_property(TARGET Freetype::Freetype APPEND PROPERTY
        INTERFACE_LINK_LIBRARIES "${NEKO_FREETYPE_DEP_${_neko_ft_dep}}")
    endif()
  endforeach()
endif()

# Directory roots of third-party headers, as reported by find_package().  They
# are filtered by neko_filter_third_party_include_dirs() before
# apply_compiler_warnings() consumes them.
#
# CMake emits -isystem for the include directories of imported targets, but it
# drops that flag when the directory is also a compiler default search path --
# on macOS the Homebrew prefixes (/usr/local/include on Intel,
# /opt/homebrew/include on Apple Silicon) are such directories.  Their headers
# would then be found through the compiler's default search path, which some
# toolchains classify as a *user* directory, and third-party C headers would be
# compiled with the project's -Werror set (observed in macOS CI: libjpeg's
# jpeg_create_decompress macro and OpenSSL's safestack.h, both expanding
# old-style casts).  See cmake/CompilerWarnings.cmake for the treatment.
set(NEKO_THIRD_PARTY_INCLUDE_DIRS
  ${ZLIB_INCLUDE_DIRS}
  ${JPEG_INCLUDE_DIRS}
  ${FREETYPE_INCLUDE_DIRS}
  ${OPENSSL_INCLUDE_DIR}
  ${WebP_INCLUDE_DIR}
  ${AVIF_INCLUDE_DIR}
  ${FFMPEG_INCLUDE_DIRS}
  ${SQLite3_INCLUDE_DIRS}
)

# JavaScript runtime: QuickJS (quickjs-ng v0.16.1), pinned by content hash and
# built from source as a static library.  It is wrapped behind neko::javascript's
# own interface; the third-party headers never leak into our public API.
# QJS_BUILD_LIBC stays OFF so the file/OS stdlib modules are not compiled in
# (we provide our own sandboxed bindings, e.g. console).
include(FetchContent)
set(QJS_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(QJS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(QJS_BUILD_LIBC OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
  quickjs
  URL https://github.com/quickjs-ng/quickjs/archive/refs/tags/v0.16.1.tar.gz
  URL_HASH SHA256=4b3c11f37dab2c58bdeccbaeb23b923fa4a9798a45e50be6af55f3e75b616ea0
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
# MSVC's unoptimized interpreter frames exhaust QuickJS's 1 MiB stack
# budget on ordinary recursive page scripts. Optimize the interpreter even
# in Debug, keeping its stack limit, debug symbols and the Debug CRT.
function(neko_add_quickjs)
  if(CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    # /RTC1 conflicts with /O1. Scope the legacy CMake flags to the
    # dependency directory, leaving the browser and test flags untouched.
    string(REGEX REPLACE "[/-](RTC[1csu]+|Od|Ob0)( |$)" " "
      CMAKE_C_FLAGS_DEBUG "${CMAKE_C_FLAGS_DEBUG}")
  endif()

  FetchContent_MakeAvailable(quickjs)
  if(CMAKE_C_COMPILER_ID STREQUAL "MSVC" AND TARGET qjs)
    # quickjs-ng also adds /Od itself. CMake 4 with CMP0184 NEW puts
    # runtime checks in a target property instead of CMAKE_C_FLAGS_DEBUG.
    get_target_property(qjs_options qjs COMPILE_OPTIONS)
    list(REMOVE_ITEM qjs_options /Od)
    set_target_properties(qjs PROPERTIES
      COMPILE_OPTIONS "${qjs_options}"
      MSVC_RUNTIME_CHECKS "")
    target_compile_options(qjs PRIVATE "$<$<CONFIG:Debug>:/O1>")
  endif()
endfunction()
neko_add_quickjs()
FetchContent_GetProperties(quickjs)

# Third-party code must never fail the build on its own warnings: strip any
# warnings-as-errors flag that the dependency (or a parent scope) enabled.
# Our own targets opt into strict warnings via apply_compiler_warnings().
if(TARGET qjs)
  if(MSVC)
    target_compile_options(qjs PRIVATE /WX-)
  else()
    target_compile_options(qjs PRIVATE -Wno-error)
  endif()
endif()

# -----------------------------------------------------------------------------
# Global tooling integration (warnings, sanitizers, coverage)
# -----------------------------------------------------------------------------
include(cmake/CompilerWarnings.cmake)
include(cmake/Sanitizers.cmake)
# Dependency linkability checks (used by the top level and by every directory
# that finds its own dependencies, e.g. src/ui for Qt6).
include(cmake/CheckLinkableDependencies.cmake)

# Directories that provide the C standard library headers must not be
# re-declared as system include directories (see
# neko_filter_third_party_include_dirs()); everything else is passed on to
# apply_compiler_warnings().
neko_filter_third_party_include_dirs(
  NEKO_THIRD_PARTY_SYSTEM_INCLUDE_DIRS NEKO_THIRD_PARTY_INCLUDE_DIRS)

# ctest entry point; test suites register via add_test().
enable_testing()

# -----------------------------------------------------------------------------
# Subdirectories
# -----------------------------------------------------------------------------
add_subdirectory(src)

if(NEKO_BUILD_UI)
  add_subdirectory(src/ui)
endif()

# The release preset ships the CLI (also the child process entry point) and
# the optional GUI. Keep QuickJS tests and development tools out of ALL, while
# retaining the qjs library through the browser's normal link dependencies.
if(CMAKE_BUILD_TYPE STREQUAL "Release" AND NOT NEKO_BUILD_TESTS)
  set_property(DIRECTORY "${quickjs_SOURCE_DIR}" PROPERTY EXCLUDE_FROM_ALL TRUE)
  if(NEKO_BUILD_UI)
    set_property(TARGET neko_gui_screenshot neko_gui_perf PROPERTY EXCLUDE_FROM_ALL TRUE)
  endif()
endif()

if(NEKO_BUILD_TESTS)
  add_subdirectory(tests)
endif()

# -----------------------------------------------------------------------------
# Dependency linkability
# -----------------------------------------------------------------------------
# A dependency that resolved to a target without a library file would silently
# drop out of the link line (unresolved externals much later); report every
# dependency's file and fail early when one is missing.  Qt targets are checked
# where they are found (src/ui, tests/unit), because imported targets are
# visible only in the directory that created them.  See
# cmake/CheckLinkableDependencies.cmake.
neko_verify_linkable_dependencies(
  ZLIB::ZLIB
  JPEG::JPEG
  Freetype::Freetype
  OpenSSL::SSL
  OpenSSL::Crypto
  WebP::webp
  AVIF::avif
  FFmpeg::FFmpeg
  SQLite3::SQLite3
)

# -----------------------------------------------------------------------------
# Configure summary
# -----------------------------------------------------------------------------
message(STATUS "")
message(STATUS "neko-browser ${PROJECT_VERSION} (${CMAKE_BUILD_TYPE})")
message(STATUS "  C++ standard        : C++${CMAKE_CXX_STANDARD}")
message(STATUS "  Compiler            : ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}")
message(STATUS "  Generator           : ${CMAKE_GENERATOR}")
message(STATUS "  Tests               : ${NEKO_BUILD_TESTS}")
message(STATUS "  GUI (Qt6)           : ${NEKO_BUILD_UI}")
message(STATUS "  Warnings as errors  : ${NEKO_WARNINGS_AS_ERRORS}")
message(STATUS "  Sanitizers          : '${NEKO_SANITIZERS}'")
message(STATUS "  Static vcpkg deps   : ${NEKO_VCPKG_STATIC_DEPS}")
message(STATUS "  Coverage            : ${NEKO_ENABLE_COVERAGE}")
message(STATUS "  LTO                 : ${NEKO_ENABLE_LTO}")
message(STATUS "  ZLIB                : ${ZLIB_VERSION}")
message(STATUS "  JPEG                : ${JPEG_VERSION}")
message(STATUS "  OpenSSL             : ${OPENSSL_VERSION}")
message(STATUS "")
