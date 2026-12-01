add_library(sv_ir_sdc STATIC
  src/sdc.cpp
)
add_library(sv::ir_sdc ALIAS sv_ir_sdc)
set_target_properties(sv_ir_sdc PROPERTIES EXPORT_NAME ir_sdc)

target_sources(sv_ir_sdc
  PUBLIC
    FILE_SET HEADERS
    BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/include"
    FILES
      include/sv/ir_sdc/sdc.hpp
)

target_link_libraries(sv_ir_sdc
  PUBLIC
    sv::base
    sv::spine
    sv::plugin
)

svlang_apply_strict_cxx(sv_ir_sdc)
