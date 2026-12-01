add_library(sv_spine STATIC
  src/canonical_path.cpp
  src/overlay.cpp
  src/design_graph.cpp
)
add_library(sv::spine ALIAS sv_spine)
set_target_properties(sv_spine PROPERTIES EXPORT_NAME spine)

target_sources(sv_spine
  PUBLIC
    FILE_SET HEADERS
    BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/include"
    FILES
      include/sv/spine/canonical_path.hpp
      include/sv/spine/overlay.hpp
      include/sv/spine/design_graph.hpp
)

target_link_libraries(sv_spine
  PUBLIC
    sv::base
    sv::syntax
    sv::sema
    sv::ir_rtl
    sv::ir_power
)

svlang_apply_strict_cxx(sv_spine)
