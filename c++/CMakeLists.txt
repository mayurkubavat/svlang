cmake_minimum_required(VERSION 3.28)

project(
  svlang
  VERSION 0.6.2
  DESCRIPTION "Pure C++23 IEEE 1800-2023 SystemVerilog shared compiler & EDA spine (side-by-side with Rust svlang)"
  HOMEPAGE_URL "https://github.com/mayurkubavat/svlang"
  LANGUAGES CXX)

# Enforce out-of-source builds when configured as the top-level project.
if(PROJECT_IS_TOP_LEVEL AND CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
  message(FATAL_ERROR "In-source builds are not permitted. Use `cmake --preset dev`.")
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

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
option(SVLANG_VERIFY_INTERFACE_HEADER_SETS "Verify every public header is self-contained" ${PROJECT_IS_TOP_LEVEL})

if(SVLANG_VERIFY_INTERFACE_HEADER_SETS)
  set(CMAKE_VERIFY_INTERFACE_HEADER_SETS ON)
endif()

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/CompilerWarnings.cmake")
if(PROJECT_IS_TOP_LEVEL)
  include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/Sanitizers.cmake")
endif()

# Tiered acyclic vertical spine (Stages 0-4):
# sv::base -> sv::syntax -> sv::sema -> sv::ir_rtl -> {sv::ir_power -> sv::kdb, sv::lint -> sv::lsp}.
add_subdirectory(libs/sv_base)
add_subdirectory(libs/sv_syntax)
add_subdirectory(libs/sv_sema)
add_subdirectory(libs/sv_ir_rtl)
add_subdirectory(libs/sv_ir_power)
add_subdirectory(libs/sv_kdb)
add_subdirectory(libs/sv_lint)
add_subdirectory(libs/sv_lsp)

if(SVLANG_BUILD_CLI)
  add_subdirectory(apps/svlang_cpp)
endif()

if(SVLANG_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

if(SVLANG_INSTALL)
  include(GNUInstallDirs)
  include(CMakePackageConfigHelpers)

  install(
    TARGETS sv_base sv_syntax sv_sema sv_ir_rtl sv_ir_power sv_kdb sv_lint sv_lsp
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
endif()
