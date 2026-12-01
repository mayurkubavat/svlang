add_library(sv_dap_wcp STATIC
  src/wcp.cpp
  src/dap.cpp
)
add_library(sv::dap_wcp ALIAS sv_dap_wcp)
set_target_properties(sv_dap_wcp PROPERTIES EXPORT_NAME dap_wcp)

target_sources(sv_dap_wcp
  PUBLIC
    FILE_SET HEADERS
    BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/include"
    FILES
      include/sv/dap_wcp/wcp.hpp
      include/sv/dap_wcp/dap.hpp
)

target_link_libraries(sv_dap_wcp
  PUBLIC
    sv::base
    sv::spine
    sv::db
    sv::views
)

svlang_apply_strict_cxx(sv_dap_wcp)
