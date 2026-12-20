add_library(
  sv_ir_rtl STATIC
  src/netlist.cpp
  src/passes.cpp
  src/lower_hierarchy.cpp
  src/lower_comb_seq.cpp
  src/lower_stmt_exec.cpp
  src/lower_expr.cpp
  src/emit.cpp)

add_library(sv::ir_rtl ALIAS sv_ir_rtl)
set_target_properties(sv_ir_rtl PROPERTIES EXPORT_NAME ir_rtl)

target_sources(
  sv_ir_rtl
  PUBLIC FILE_SET HEADERS
         BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/include"
         FILES
           include/sv/ir_rtl/emit.hpp
           include/sv/ir_rtl/lower.hpp
           include/sv/ir_rtl/netlist.hpp
           include/sv/ir_rtl/pass_manager.hpp)

target_link_libraries(sv_ir_rtl PUBLIC sv::sema)
svlang_apply_strict_cxx(sv_ir_rtl)
