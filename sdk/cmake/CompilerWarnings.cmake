# Strict warning, -fno-exceptions, and -fno-rtti policy for svlang/c++ C++23 core targets.

include(CheckCXXCompilerFlag)
check_cxx_compiler_flag("-Wno-missing-designated-field-initializers" SVLANG_HAS_WNO_MISSING_DESIG_INIT)

function(svlang_apply_strict_cxx target_name)
  target_compile_features(${target_name} PUBLIC cxx_std_23)
  target_compile_options(${target_name} PRIVATE
    -fno-exceptions
    -fno-rtti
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
  )
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(${target_name} PRIVATE -Wno-missing-field-initializers)
  elseif(SVLANG_HAS_WNO_MISSING_DESIG_INIT)
    target_compile_options(${target_name} PRIVATE -Wno-missing-designated-field-initializers)
  endif()
  if(SVLANG_ENABLE_WARNINGS_AS_ERRORS)
    target_compile_options(${target_name} PRIVATE -Werror)
  endif()
endfunction()
