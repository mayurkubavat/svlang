add_library(sv_mcp STATIC
  src/task_store.cpp
  src/server.cpp
)
add_library(sv::mcp ALIAS sv_mcp)
set_target_properties(sv_mcp PROPERTIES EXPORT_NAME mcp)

target_sources(sv_mcp
  PUBLIC
    FILE_SET HEADERS
    BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/include"
    FILES
      include/sv/mcp/task_store.hpp
      include/sv/mcp/server.hpp
)

target_link_libraries(sv_mcp
  PUBLIC
    sv::base
    sv::query
    sv::syntax
    sv::sema
    sv::ir_rtl
    sv::ir_power
    sv::spine
    sv::lint
    sv::refactor
    sv::plugin
)

svlang_apply_strict_cxx(sv_mcp)
