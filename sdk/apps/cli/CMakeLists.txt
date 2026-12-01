add_executable(svlang-cpp main.cpp)
target_link_libraries(
  svlang-cpp
  PRIVATE sv::mcp
          sv::lsp
          sv::lint
          sv::db
          sv::kdb
          sv::ir_sc
          sv::ir_sdc
          sv::ir_rdl
          sv::plugin
          sv::refactor
          sv::spine
          sv::ir_power
          sv::ir_rtl
          sv::sema
          sv::syntax
          sv::query
          sv::base)
svlang_apply_strict_cxx(svlang-cpp)
