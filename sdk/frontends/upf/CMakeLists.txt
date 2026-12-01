add_library(sv_ir_power STATIC
  src/upf.cpp
)
add_library(sv::ir_power ALIAS sv_ir_power)
set_target_properties(sv_ir_power PROPERTIES EXPORT_NAME ir_power)

target_sources(sv_ir_power
  PUBLIC
    FILE_SET HEADERS
    BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/include"
    FILES
      include/sv/ir_power/upf.hpp
)

target_link_libraries(sv_ir_power
  PUBLIC
    sv::ir_rtl
    sv::sema
    sv::base
)

svlang_apply_strict_cxx(sv_ir_power)
