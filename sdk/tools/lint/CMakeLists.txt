add_library(sv_lint STATIC
  src/linter.cpp
  src/rules_rtl.cpp
  src/rules_sva.cpp
  src/rules_style_security.cpp
  src/rules_types_readability.cpp
  src/rules_perf_design.cpp
  src/rules_correctness_concurrency.cpp
  src/rules_coverage_oop.cpp
  src/rules_randomization.cpp
  src/rules_methodology.cpp
  src/rules_uvm_components.cpp
  src/rules_uvm_seq_ral_tlm.cpp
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
