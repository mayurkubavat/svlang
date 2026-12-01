add_library(sv_ir_sc STATIC
  src/systemc.cpp
  src/uvm_emit.cpp
)
add_library(sv::ir_sc ALIAS sv_ir_sc)
set_target_properties(sv_ir_sc PROPERTIES EXPORT_NAME ir_sc)

target_sources(sv_ir_sc
  PUBLIC
    FILE_SET HEADERS
    BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/include"
    FILES
      include/sv/ir_sc/systemc.hpp
)

target_link_libraries(sv_ir_sc
  PUBLIC
    sv::base
    sv::syntax
    sv::ir_rtl
    sv::spine
    sv::plugin
)

svlang_apply_strict_cxx(sv_ir_sc)
