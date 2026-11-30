add_library(
  sv_sema STATIC
  src/elab.cpp
  src/elab_eval.cpp
  src/elab_eval_ops.cpp
  src/elab_const_func.cpp
  src/elab_class.cpp
  src/elab_clocking_bind.cpp
  src/elab_program_checker.cpp)

add_library(sv::sema ALIAS sv_sema)
set_target_properties(sv_sema PROPERTIES EXPORT_NAME sema)

target_sources(
  sv_sema
  PUBLIC FILE_SET HEADERS
         BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/include"
         FILES
           include/sv/sema/elab.hpp)

target_link_libraries(sv_sema PUBLIC sv::syntax sv::base)
svlang_apply_strict_cxx(sv_sema)
