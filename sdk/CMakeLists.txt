cmake_minimum_required(VERSION 3.28)

project(
  svlang
  VERSION 0.10.5
  DESCRIPTION "svlang-sdk: Pure C++23 & C ABI Hardware/EDA SDK (SV/RTL/UPF/Plugins/Arrow)"
  HOMEPAGE_URL "https://github.com/mayurkubavat/svlang"
  LANGUAGES C CXX)

# Enforce out-of-source builds when configured as the top-level project.
if(PROJECT_IS_TOP_LEVEL AND CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
  message(FATAL_ERROR "In-source builds are not permitted. Use `cmake --preset dev`.")
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(PROJECT_IS_TOP_LEVEL)
  set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
  find_program(SVLANG_CCACHE_BIN ccache)
  if(SVLANG_CCACHE_BIN)
    set(CMAKE_CXX_COMPILER_LAUNCHER "${SVLANG_CCACHE_BIN}")
  endif()
endif()

option(SVLANG_BUILD_TESTS "Build svlang/c++ unit test suites" ${PROJECT_IS_TOP_LEVEL})
option(SVLANG_BUILD_CLI "Build svlang-cpp standalone parity CLI" ${PROJECT_IS_TOP_LEVEL})
option(SVLANG_INSTALL "Generate CMake install and find_package(svlang CONFIG) rules" ${PROJECT_IS_TOP_LEVEL})
option(SVLANG_ENABLE_ASAN_UBSAN "Enable AddressSanitizer + UndefinedBehaviorSanitizer" OFF)
option(SVLANG_ENABLE_TSAN "Enable ThreadSanitizer (mutually exclusive with ASan)" OFF)
option(SVLANG_ENABLE_WARNINGS_AS_ERRORS "Treat compiler warnings as errors (-Werror)" ${PROJECT_IS_TOP_LEVEL})
option(SVLANG_ENABLE_CLANG_TIDY "Run clang-tidy incrementally during compilation via Ninja" OFF)
option(SVLANG_VERIFY_INTERFACE_HEADER_SETS "Verify every public header is self-contained" ${PROJECT_IS_TOP_LEVEL})
set(SVLANG_MIN_IEEE_EDITION "1364" CACHE STRING
    "Compile-time minimum IEEE Verilog/SystemVerilog edition (1364, 2005, 2009, 2012, 2017, 2023)")
set_property(CACHE SVLANG_MIN_IEEE_EDITION PROPERTY STRINGS 1364 2005 2009 2012 2017 2023)
if(NOT SVLANG_MIN_IEEE_EDITION MATCHES "^(1364|2005|2009|2012|2017|2023)$")
  message(FATAL_ERROR
      "SVLANG_MIN_IEEE_EDITION must be one of 1364, 2005, 2009, 2012, 2017, 2023 (got '${SVLANG_MIN_IEEE_EDITION}')")
endif()

if(SVLANG_ENABLE_CLANG_TIDY)
  find_program(
    SVLANG_CLANG_TIDY_BIN
    NAMES clang-tidy
    HINTS /opt/homebrew/opt/llvm/bin /usr/local/opt/llvm/bin)
  if(NOT SVLANG_CLANG_TIDY_BIN)
    message(FATAL_ERROR "SVLANG_ENABLE_CLANG_TIDY=ON but clang-tidy was not found on PATH.")
  endif()
  set(_sv_tidy_cmd
      "${SVLANG_CLANG_TIDY_BIN}"
      "--quiet"
      "--extra-arg=-Wno-missing-designated-field-initializers")
  if(APPLE AND CMAKE_OSX_SYSROOT)
    list(APPEND _sv_tidy_cmd "--extra-arg=-isysroot${CMAKE_OSX_SYSROOT}")
  endif()
  set(CMAKE_CXX_CLANG_TIDY ${_sv_tidy_cmd})
endif()

if(SVLANG_VERIFY_INTERFACE_HEADER_SETS)
  set(CMAKE_VERIFY_INTERFACE_HEADER_SETS ON)
endif()

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/CompilerWarnings.cmake")
if(PROJECT_IS_TOP_LEVEL)
  include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/Sanitizers.cmake")
endif()

# Tiered acyclic vertical spine (Layers 0-4):
# Layer 0 (core):      sv::base -> sv::query
# Layer 1 (frontends): sv::syntax -> sv::sema (frontends/sv), sv::ir_power (frontends/upf)
# Layer 1/2 (ir/core): sv::ir_rtl (ir/rtl) -> sv::ir_power -> sv::spine (core/spine) -> sv::plugin (core/plugin)
#                      sv::ir_rtl + sv::ir_power -> sv::kdb (ir/kdb)
# Layer 4 (tools):     sv::lint (tools/lint) -> sv::refactor (core/refactor), sv::lsp (tools/lsp)
# Layer 3 (abi/bind):  sv::c_api + sv::sdk_c (abi/c) + header-only sv::sdk_cpp (bindings/cpp) + sv::sdk
add_subdirectory(core/base)
add_subdirectory(core/query)
add_subdirectory(frontends/sv/syntax)
add_subdirectory(frontends/sv/sema)
add_subdirectory(analysis)
add_subdirectory(ir/rtl)
add_subdirectory(frontends/upf)
add_subdirectory(core/spine)
add_subdirectory(ir/kdb)
add_subdirectory(ir/svdb)
add_subdirectory(ir/views)
add_subdirectory(tools/lint)
add_subdirectory(core/refactor)
add_subdirectory(core/plugin)
add_subdirectory(frontends/systemc)
add_subdirectory(frontends/sdc)
add_subdirectory(frontends/rdl)
add_subdirectory(tools/lsp)
add_subdirectory(tools/mcp)
add_subdirectory(tools/dap_wcp)
add_subdirectory(abi/c)

# Thin header-only C++23 RAII facade over the frozen C ABI (`<svsdk/session.hpp>`).
add_library(sv_sdk_cpp INTERFACE)
add_library(sv::sdk_cpp ALIAS sv_sdk_cpp)
set_target_properties(sv_sdk_cpp PROPERTIES EXPORT_NAME sdk_cpp)
target_sources(
  sv_sdk_cpp
  INTERFACE FILE_SET HEADERS
            BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/bindings/cpp/include"
            FILES bindings/cpp/include/svsdk/session.hpp)
target_link_libraries(sv_sdk_cpp INTERFACE sv::sdk_c)
target_compile_features(sv_sdk_cpp INTERFACE cxx_std_23)

# Umbrella SDK target (`sv::sdk`) linking the full pure-C++23 spine + C ABI.
add_library(sv_sdk INTERFACE)
add_library(sv::sdk ALIAS sv_sdk)
set_target_properties(sv_sdk PROPERTIES EXPORT_NAME sdk)
target_link_libraries(
  sv_sdk
  INTERFACE sv::c_api
            sv::dap_wcp
            sv::mcp
            sv::lsp
            sv::kdb
            sv::ir_sc
            sv::ir_sdc
            sv::ir_rdl
            sv::analysis)
target_compile_features(sv_sdk INTERFACE cxx_std_23)

if(SVLANG_BUILD_CLI)
  add_subdirectory(apps/cli)
endif()

if(SVLANG_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

if(SVLANG_INSTALL)
  include(GNUInstallDirs)
  include(CMakePackageConfigHelpers)

  install(
    TARGETS sv_base
            sv_query
            sv_syntax
            sv_sema
            sv_analysis
            sv_ir_rtl
            sv_ir_power
            sv_ir_sc
            sv_ir_sdc
            sv_ir_rdl
            sv_spine
            sv_kdb
            sv_db
            sv_views
            sv_lint
            sv_refactor
            sv_plugin
            sv_lsp
            sv_mcp
            sv_dap_wcp
            sv_c_api
            svlang_sdk_c
            sv_sdk_cpp
            sv_sdk
    EXPORT svlangTargets
    ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
    LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
    FILE_SET HEADERS DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
  )

  install(
    EXPORT svlangTargets
    FILE svlangTargets.cmake
    NAMESPACE sv::
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/svlang"
  )

  configure_package_config_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/svlangConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/svlangConfig.cmake"
    INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/svlang"
  )

  write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/svlangConfigVersion.cmake"
    VERSION "${PROJECT_VERSION}"
    COMPATIBILITY SameMajorVersion
  )

  install(
    FILES
      "${CMAKE_CURRENT_BINARY_DIR}/svlangConfig.cmake"
      "${CMAKE_CURRENT_BINARY_DIR}/svlangConfigVersion.cmake"
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/svlang"
  )

  configure_package_config_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/svlang-sdkConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/svlang-sdkConfig.cmake"
    INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/svlang-sdk"
  )

  write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/svlang-sdkConfigVersion.cmake"
    VERSION "${PROJECT_VERSION}"
    COMPATIBILITY SameMajorVersion
  )

  install(
    FILES
      "${CMAKE_CURRENT_BINARY_DIR}/svlang-sdkConfig.cmake"
      "${CMAKE_CURRENT_BINARY_DIR}/svlang-sdkConfigVersion.cmake"
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/svlang-sdk"
  )

  configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/svlang-sdk.pc.in"
    "${CMAKE_CURRENT_BINARY_DIR}/svlang-sdk.pc"
    @ONLY
  )

  install(
    FILES "${CMAKE_CURRENT_BINARY_DIR}/svlang-sdk.pc"
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/pkgconfig"
  )
endif()
