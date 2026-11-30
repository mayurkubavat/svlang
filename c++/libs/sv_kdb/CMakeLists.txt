add_library(sv_kdb STATIC
  src/kdb.cpp
)
add_library(sv::kdb ALIAS sv_kdb)
set_target_properties(sv_kdb PROPERTIES EXPORT_NAME kdb)

target_sources(sv_kdb
  PUBLIC
    FILE_SET HEADERS
    BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/include"
    FILES
      include/sv/kdb/kdb.hpp
)

target_link_libraries(sv_kdb
  PUBLIC
    sv::ir_power
    sv::ir_rtl
    sv::base
)

svlang_apply_strict_cxx(sv_kdb)
