add_library(
  sv_query STATIC
  src/filelist.cpp
  src/host.cpp
  src/workspace.cpp)

add_library(sv::query ALIAS sv_query)
set_target_properties(sv_query PROPERTIES EXPORT_NAME query)

target_sources(
  sv_query
  PUBLIC FILE_SET HEADERS
         BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/include"
         FILES
           include/sv/query/filelist.hpp
           include/sv/query/host.hpp
           include/sv/query/workspace.hpp)

target_link_libraries(sv_query PUBLIC sv::base)
svlang_apply_strict_cxx(sv_query)
