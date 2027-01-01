# =============================================================================
# Test suites.  Only included when NEKO_BUILD_TESTS is ON (root CMakeLists).
#
# Layout:
#   tests/unit/       fast unit tests (no I/O beyond temp files)
#   tests/integration/  (Phase 2+) engine-level integration tests
#   tests/network/    (Phase 2+) network stack tests
#   tests/html/       (Phase 3+)
#   tests/css/        (Phase 4+)
#   tests/layout/     (Phase 5+)
#   tests/rendering/  (Phase 6+)
#   tests/fuzz/       (Phase 1+)
#   tests/web-platform/ (Phase 13+)
# =============================================================================

add_subdirectory(unit)

# Explicitly requested by developers. Timing is evidence, never a CTest gate.
add_executable(neko_parse_bench EXCLUDE_FROM_ALL parse_bench.cpp)
target_link_libraries(neko_parse_bench PRIVATE neko::html neko::css)
apply_compiler_warnings(neko_parse_bench)

# -----------------------------------------------------------------------------
# The checked-in WebIDL-generated bindings must match their .webidl sources
# (tools/webidl/gen.py).  The generator runs clang-format so the output also
# satisfies the formatting gate; without clang-format the check cannot be
# meaningful, so it is skipped rather than failed.
# -----------------------------------------------------------------------------
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND AND TARGET neko_browser)
  add_test(NAME HeadlessNavigation.RedirectedDocument
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/integration/headless_navigation.py"
            "$<TARGET_FILE:neko_browser>")
  set_tests_properties(HeadlessNavigation.RedirectedDocument PROPERTIES TIMEOUT 45)
endif()
find_program(NEKO_CLANG_FORMAT NAMES clang-format clang-format-18)
if(Python3_Interpreter_FOUND AND NEKO_CLANG_FORMAT)
  add_test(
    NAME webidl.generated_sources_up_to_date
    COMMAND "${CMAKE_COMMAND}" -E env "CLANG_FORMAT=${NEKO_CLANG_FORMAT}"
            "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/webidl/gen.py" --check)
endif()

# -----------------------------------------------------------------------------
# libFuzzer harnesses (Clang only, opt-in via NEKO_BUILD_FUZZERS).  The
# deterministic corpus replay lives in tests/unit/fuzz and always builds.
# -----------------------------------------------------------------------------
if(NEKO_BUILD_FUZZERS)
  add_subdirectory(fuzz)
endif()

# -----------------------------------------------------------------------------
# Build-system regression test (no compiled target): the third-party include
# filter must keep directories that provide the C standard library headers out
# of the list apply_compiler_warnings() re-declares with -isystem -- doing so
# put them ahead of the C++ standard library and broke <cstddef>/<cstdint> on
# macOS CI.  See cmake/CompilerWarnings.cmake.
# -----------------------------------------------------------------------------
add_test(
  NAME build_system.third_party_include_filter
  COMMAND ${CMAKE_COMMAND}
    -DNEKO_MODULE_DIR=${PROJECT_SOURCE_DIR}/cmake
    -DNEKO_TEST_SCRATCH_DIR=${CMAKE_CURRENT_BINARY_DIR}/third_party_include_filter
    -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/third_party_include_filter_test.cmake)

# -----------------------------------------------------------------------------
# Build-system regression test (no compiled target): every visible build / test
# preset must name the configuration its configure preset selects.  On a
# multi-configuration generator (Visual Studio, Ninja Multi-Config) a preset
# without "configuration" builds the generator default -- Debug -- so
# `--preset release` used to produce Debug binaries; see the script for the
# Windows CI evidence.
# -----------------------------------------------------------------------------
add_test(
  NAME build_system.preset_configuration
  COMMAND ${CMAKE_COMMAND}
    -DNEKO_PRESETS_FILE=${PROJECT_SOURCE_DIR}/CMakePresets.json
    -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/preset_configuration_test.cmake)
