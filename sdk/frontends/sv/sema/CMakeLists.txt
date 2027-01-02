add_library(
  sv_sema STATIC
  src/elab.cpp
  src/elab_body_cache.cpp
  src/elab_partition_cache.cpp
  src/sema_partition.cpp
  src/type_guid.cpp
  src/elab_const_value.cpp
  src/elab_eval.cpp
  src/elab_eval_ops.cpp
  src/elab_const_func.cpp
  src/elab_class.cpp
  src/elab_clocking_bind.cpp
  src/elab_conformance_oop.cpp
  src/elab_conformance_dpi_scope.cpp
  src/elab_conformance_misc.cpp
  src/elab_conformance_warnings.cpp
  src/elab_constraints.cpp
  src/elab_program_checker.cpp
  src/sdf_annotator.cpp
  src/type_format.cpp
  src/design_index.cpp
  src/design_lookup.cpp
  src/type_resolver.cpp
  src/expr_type.cpp
  src/call_resolver.cpp)

add_library(sv::sema ALIAS sv_sema)
set_target_properties(sv_sema PROPERTIES EXPORT_NAME sema)

target_sources(
  sv_sema
  PUBLIC FILE_SET HEADERS
         BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/include"
         FILES
           include/sv/sema/elab.hpp
           include/sv/sema/elab_const_value.hpp
           include/sv/sema/sema_partition.hpp
           include/sv/sema/type_guid.hpp
           include/sv/sema/sdf_annotator.hpp
           include/sv/sema/type_format.hpp
           include/sv/sema/design_index.hpp
           include/sv/sema/type_resolver.hpp)

target_link_libraries(sv_sema PUBLIC sv::syntax)
svlang_apply_strict_cxx(sv_sema)
