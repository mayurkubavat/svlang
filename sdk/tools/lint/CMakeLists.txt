add_library(sv_lint STATIC
  src/linter.cpp
  src/rules_rtl.cpp
  src/rules_sva.cpp
  src/rules_style_dep.cpp
  src/rules_wave3.cpp
  src/rules_wave4.cpp
  src/rules_wave5.cpp
  src/rules_wave6_cov_oop.cpp
  src/rules_wave6_rnd.cpp
  src/rules_wave7.cpp
  src/rules_wave8_uvm_a.cpp
  src/rules_wave8_uvm_b.cpp
)
add_library(sv::lint ALIAS sv_lint)
set_target_properties(sv_lint PROPERTIES EXPORT_NAME lint)

target_sources(sv_lint
  PUBLIC
    FILE_SET HEADERS
    BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/include"
    FILES
      include/sv/lint/linter.hpp
)

target_link_libraries(sv_lint
  PUBLIC
    sv::ir_rtl
    sv::sema
    sv::syntax
    sv::base
)

svlang_apply_strict_cxx(sv_lint)
