add_library(
  sv_syntax STATIC
  src/source.cpp
  src/edition.cpp
  src/lexer.cpp
  src/preprocessor.cpp
  src/preprocessor_macro.cpp
  src/preprocessor_meta.cpp
  src/protect.cpp
  src/parser_core.cpp
  src/parser_decl.cpp
  src/parser_clocking_bind.cpp
  src/parser_class.cpp
  src/parser_sva.cpp
  src/parser_sva_ext.cpp
  src/parser_crv_cov.cpp
  src/parser_stmt.cpp
  src/parser_expr.cpp
  src/parser_types_ext.cpp
  src/parser_clauses.cpp
  src/parser_span.cpp
  src/rewriter.cpp
  src/interface_summary.cpp
  src/workspace_driver.cpp)

add_library(sv::syntax ALIAS sv_syntax)
set_target_properties(sv_syntax PROPERTIES EXPORT_NAME syntax)

target_sources(
  sv_syntax
  PUBLIC FILE_SET HEADERS
         BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/include"
         FILES
           include/sv/syntax/ast.hpp
           include/sv/syntax/edition.hpp
           include/sv/syntax/interface_summary.hpp
           include/sv/syntax/lexer.hpp
           include/sv/syntax/parser.hpp
           include/sv/syntax/preprocessor.hpp
           include/sv/syntax/protect.hpp
           include/sv/syntax/rewriter.hpp
           include/sv/syntax/source.hpp
           include/sv/syntax/token.hpp
           include/sv/syntax/workspace_driver.hpp)

target_link_libraries(sv_syntax PUBLIC sv::query)
svlang_apply_strict_cxx(sv_syntax)
