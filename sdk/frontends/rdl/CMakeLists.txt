add_library(sv_ir_rdl STATIC
  src/rdl.cpp
)
add_library(sv::ir_rdl ALIAS sv_ir_rdl)
set_target_properties(sv_ir_rdl PROPERTIES EXPORT_NAME ir_rdl)

target_sources(sv_ir_rdl
  PUBLIC
    FILE_SET HEADERS
    BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/include"
    FILES
      include/sv/ir_rdl/rdl.hpp
)

target_link_libraries(sv_ir_rdl
  PUBLIC
    sv::base
    sv::spine
    sv::plugin
)

svlang_apply_strict_cxx(sv_ir_rdl)
