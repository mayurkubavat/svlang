# Strict warning, -fno-exceptions, -fno-rtti, and fatal linker-warning policy
# for svlang/c++ C++23 core targets.

include(CheckCXXCompilerFlag)
include(CheckLinkerFlag)
check_cxx_compiler_flag("-Wno-missing-designated-field-initializers" SVLANG_HAS_WNO_MISSING_DESIG_INIT)
check_cxx_compiler_flag("-Wunreachable-code-return" SVLANG_HAS_WUNREACHABLE_CODE_RETURN)
check_cxx_compiler_flag("-Wextra-semi" SVLANG_HAS_WEXTRA_SEMI)
if(APPLE)
  check_linker_flag(CXX "LINKER:-fatal_warnings" SVLANG_HAS_LINKER_FATAL_WARNINGS)
elseif(UNIX)
  check_linker_flag(CXX "LINKER:--fatal-warnings" SVLANG_HAS_LINKER_FATAL_WARNINGS)
endif()

function(svlang_apply_strict_cxx target_name)
  target_compile_features(${target_name} PUBLIC cxx_std_23)
  get_target_property(_sv_target_type ${target_name} TYPE)
  if(MSVC)
    target_compile_definitions(${target_name} PRIVATE
      NOMINMAX
      WIN32_LEAN_AND_MEAN
      _CRT_SECURE_NO_WARNINGS
    )
    target_compile_options(${target_name} PRIVATE
      /EHs-c-
      /GR-
      /fp:precise
      /W4
      /permissive-
      /Zc:__cplusplus
      /utf-8
      /wd4324
      /wd4530
      /wd4577
      /wd4702
    )
    if(NOT SVLANG_BUILD_TESTS)
      target_compile_definitions(${target_name} PRIVATE _HAS_EXCEPTIONS=0)
    endif()
    if(SVLANG_ENABLE_WARNINGS_AS_ERRORS)
      target_compile_options(${target_name} PRIVATE /WX)
      if(_sv_target_type STREQUAL "EXECUTABLE" OR _sv_target_type STREQUAL "SHARED_LIBRARY" OR _sv_target_type STREQUAL "MODULE_LIBRARY")
        target_link_options(${target_name} PRIVATE /WX)
      endif()
    endif()
    return()
  endif()
  target_compile_options(${target_name} PRIVATE
    -fno-exceptions
    -fno-rtti
    -ffp-contract=off
    -Wall
    -Wextra
    -Wpedantic
    -Wshadow
    -Wconversion
    -Wsign-conversion
    -Wnull-dereference
    -Wdouble-promotion
    -Wformat=2
    -Wimplicit-fallthrough
    -Wnon-virtual-dtor
    -Woverloaded-virtual
    -Wundef
    -Wcast-qual
    -Wcast-align
    -Wredundant-decls
  )
  if(SVLANG_HAS_WEXTRA_SEMI)
    target_compile_options(${target_name} PRIVATE -Wextra-semi)
  endif()
  if(SVLANG_HAS_WUNREACHABLE_CODE_RETURN)
    target_compile_options(${target_name} PRIVATE -Wunreachable-code-return)
  endif()
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(${target_name} PRIVATE -Wno-missing-field-initializers)
  elseif(SVLANG_HAS_WNO_MISSING_DESIG_INIT)
    target_compile_options(${target_name} PRIVATE -Wno-missing-designated-field-initializers)
  endif()
  if(SVLANG_ENABLE_WARNINGS_AS_ERRORS)
    target_compile_options(${target_name} PRIVATE -Werror)
    if(SVLANG_HAS_LINKER_FATAL_WARNINGS AND (_sv_target_type STREQUAL "EXECUTABLE" OR _sv_target_type STREQUAL "SHARED_LIBRARY" OR _sv_target_type STREQUAL "MODULE_LIBRARY"))
      if(APPLE)
        target_link_options(${target_name} PRIVATE "LINKER:-fatal_warnings")
      elseif(UNIX)
        target_link_options(${target_name} PRIVATE "LINKER:--fatal-warnings")
      endif()
    endif()
  endif()
endfunction()
