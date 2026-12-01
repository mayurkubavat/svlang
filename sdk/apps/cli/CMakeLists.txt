add_executable(svlang-cpp main.cpp)
target_link_libraries(svlang-cpp PRIVATE sv::lsp sv::lint sv::kdb sv::ir_power sv::ir_rtl sv::sema sv::syntax sv::base)
svlang_apply_strict_cxx(svlang-cpp)
