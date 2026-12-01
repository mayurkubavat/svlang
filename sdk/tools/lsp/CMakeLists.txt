add_library(sv_lsp STATIC
  src/server.cpp
)
add_library(sv::lsp ALIAS sv_lsp)
set_target_properties(sv_lsp PROPERTIES EXPORT_NAME lsp)

target_sources(sv_lsp
  PUBLIC
    FILE_SET HEADERS
    BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/include"
    FILES
      include/sv/lsp/server.hpp
)

target_link_libraries(sv_lsp
  PUBLIC
    sv::lint
    sv::sema
    sv::syntax
    sv::base
)

svlang_apply_strict_cxx(sv_lsp)
