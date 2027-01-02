add_library(
  sv_base STATIC
  src/arena.cpp
  src/cancel.cpp
  src/diagnostic.cpp
  src/diagnostic_render.cpp
  src/error.cpp
  src/hash.cpp
  src/json.cpp
  src/logic4.cpp
  src/mmap.cpp
  src/valsem_oracle.cpp
  src/vfs.cpp
  src/waiver.cpp
  src/work_pool.cpp)

add_library(sv::base ALIAS sv_base)
set_target_properties(sv_base PROPERTIES EXPORT_NAME base)

target_sources(
  sv_base
  PUBLIC FILE_SET HEADERS
         BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/include"
         FILES
           include/sv/base/arena.hpp
           include/sv/base/cancel.hpp
           include/sv/base/context.hpp
           include/sv/base/diag_pragma.hpp
           include/sv/base/diagnostic.hpp
           include/sv/base/epoch_arena.hpp
           include/sv/base/error.hpp
           include/sv/base/format.hpp
           include/sv/base/hash.hpp
           include/sv/base/ids.hpp
           include/sv/base/json.hpp
           include/sv/base/logic4.hpp
           include/sv/base/mmap.hpp
           include/sv/base/range_span.hpp
           include/sv/base/side_table.hpp
           include/sv/base/valsem_oracle.hpp
           include/sv/base/vfs.hpp
           include/sv/base/waiver.hpp
           include/sv/base/work_pool.hpp)

target_compile_definitions(sv_base PUBLIC SV_MIN_IEEE_EDITION=${SVLANG_MIN_IEEE_EDITION})
svlang_apply_strict_cxx(sv_base)
