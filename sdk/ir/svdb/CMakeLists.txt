add_library(sv_db STATIC
  src/svdb_codec.cpp
  src/svdb_unit_codec.cpp
  src/svdb_sema_codec.cpp
  src/svdb_catalog.cpp
  src/svdb_cas.cpp
  src/svdb_sema_cas.cpp
)
add_library(sv::db ALIAS sv_db)
set_target_properties(sv_db PROPERTIES EXPORT_NAME db)

target_sources(sv_db
  PUBLIC
    FILE_SET HEADERS
    BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/include"
    FILES
      include/sv/db/svdb.hpp
      include/sv/db/unit_cas.hpp
      include/sv/db/sema_cas.hpp
)

target_link_libraries(sv_db PUBLIC sv::spine)

svlang_apply_strict_cxx(sv_db)
