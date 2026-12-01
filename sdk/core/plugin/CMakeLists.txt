add_library(sv_plugin STATIC
  src/registry.cpp
)
add_library(sv::plugin ALIAS sv_plugin)
set_target_properties(sv_plugin PROPERTIES EXPORT_NAME plugin)

target_sources(sv_plugin
  PUBLIC
    FILE_SET HEADERS
    BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/include"
    FILES
      include/sv/plugin/registry.hpp
)

target_link_libraries(sv_plugin
  PUBLIC
    sv::base
    sv::spine
)

svlang_apply_strict_cxx(sv_plugin)
