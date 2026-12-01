add_library(sv_views STATIC
  src/ui_bridge.cpp
  src/merging_view.cpp
  src/artifact_cache.cpp
)
add_library(sv::views ALIAS sv_views)
set_target_properties(sv_views PROPERTIES EXPORT_NAME views)

target_sources(sv_views
  PUBLIC
    FILE_SET HEADERS
    BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/include"
    FILES
      include/sv/views/ui_bridge.hpp
      include/sv/views/merging_view.hpp
      include/sv/views/artifact_cache.hpp
)

target_link_libraries(sv_views
  PUBLIC
    sv::base
    sv::spine
    sv::db
)

svlang_apply_strict_cxx(sv_views)
