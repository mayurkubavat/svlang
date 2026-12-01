add_library(sv_refactor STATIC
  src/atomic_change.cpp
)
add_library(sv::refactor ALIAS sv_refactor)
set_target_properties(sv_refactor PROPERTIES EXPORT_NAME refactor)

target_sources(sv_refactor
  PUBLIC
    FILE_SET HEADERS
    BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/include"
    FILES
      include/sv/refactor/atomic_change.hpp
)

target_link_libraries(sv_refactor
  PUBLIC
    sv::base
    sv::syntax
    sv::lint
)

svlang_apply_strict_cxx(sv_refactor)
