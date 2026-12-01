add_library(sv_db STATIC
  src/svdb.cpp
)
add_library(sv::db ALIAS sv_db)
set_target_properties(sv_db PROPERTIES EXPORT_NAME db)

target_sources(sv_db
  PUBLIC
    FILE_SET HEADERS
    BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/include"
    FILES
      include/sv/db/svdb.hpp
)

target_link_libraries(sv_db
  PUBLIC
    sv::base
    sv::spine
    sv::ir_rtl
    sv::ir_power
)

svlang_apply_strict_cxx(sv_db)
