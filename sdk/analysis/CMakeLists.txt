add_library(
  sv_analysis STATIC
  src/case_and_assert.cpp
  src/dataflow.cpp
  src/driver_tracker.cpp
  src/manager.cpp)

add_library(sv::analysis ALIAS sv_analysis)
set_target_properties(sv_analysis PROPERTIES EXPORT_NAME analysis)

target_sources(
  sv_analysis
  PUBLIC FILE_SET HEADERS
         BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/include"
         FILES
           include/sv/analysis/case_and_assert.hpp
           include/sv/analysis/dataflow.hpp
           include/sv/analysis/driver_tracker.hpp
           include/sv/analysis/manager.hpp
           include/sv/analysis/types.hpp)

target_link_libraries(sv_analysis PUBLIC sv::sema)

svlang_apply_strict_cxx(sv_analysis)
