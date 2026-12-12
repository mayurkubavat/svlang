add_executable(svlang-cpp main.cpp)
target_link_libraries(
  svlang-cpp
  PRIVATE sv::mcp
          sv::lsp
          sv::db
          sv::kdb
          sv::ir_sc
          sv::ir_sdc
          sv::ir_rdl)
svlang_apply_strict_cxx(svlang-cpp)
