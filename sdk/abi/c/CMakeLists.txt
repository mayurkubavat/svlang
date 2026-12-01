set(_SV_C_API_SOURCES
  src/c_api.cpp
  src/arrow_export.cpp
)

set(_SV_C_API_HEADERS
  include/svsdk/c_api.h
  include/svsdk/arrow_abi.h
  include/svsdk/plugin_abi.h
)

set(_SV_C_API_PRIVATE_LIBS
  sv::base
  sv::query
  sv::syntax
  sv::sema
  sv::ir_rtl
  sv::ir_power
  sv::ir_sc
  sv::ir_sdc
  sv::ir_rdl
  sv::spine
  sv::refactor
  sv::plugin
  sv::kdb
  sv::db
  sv::lint
)

# Static archive target (`sv::c_api`) with zero internal `sv::*` headers exposed.
add_library(sv_c_api STATIC ${_SV_C_API_SOURCES})
add_library(sv::c_api ALIAS sv_c_api)
set_target_properties(sv_c_api PROPERTIES
  EXPORT_NAME c_api
  C_VISIBILITY_PRESET hidden
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
)

target_sources(sv_c_api
  PUBLIC
    FILE_SET HEADERS
    BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/include"
    FILES ${_SV_C_API_HEADERS}
)

target_link_libraries(sv_c_api PRIVATE ${_SV_C_API_PRIVATE_LIBS})
svlang_apply_strict_cxx(sv_c_api)

# Shared library target (`sv::sdk_c` -> `libsvlang_sdk_c`) exporting ONLY `svsdk_*` C symbols.
add_library(svlang_sdk_c SHARED ${_SV_C_API_SOURCES})
add_library(sv::sdk_c ALIAS svlang_sdk_c)
set_target_properties(svlang_sdk_c PROPERTIES
  EXPORT_NAME sdk_c
  OUTPUT_NAME svlang_sdk_c
  VERSION "${PROJECT_VERSION}"
  SOVERSION "${PROJECT_VERSION_MAJOR}"
  C_VISIBILITY_PRESET hidden
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
)

target_sources(svlang_sdk_c
  PUBLIC
    FILE_SET HEADERS
    BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/include"
    FILES ${_SV_C_API_HEADERS}
)

target_compile_definitions(svlang_sdk_c PRIVATE SVSDK_BUILDING_DLL)
target_link_libraries(svlang_sdk_c PRIVATE ${_SV_C_API_PRIVATE_LIBS})
svlang_apply_strict_cxx(svlang_sdk_c)

# Enforce strict C-only symbol export firewall so no internal C++ symbols leak
# from privately linked static archives into `libsvlang_sdk_c`.
if(APPLE)
  target_link_options(svlang_sdk_c PRIVATE "LINKER:-exported_symbol,_svsdk_*")
elseif(UNIX)
  set(_SVSDK_VERSION_SCRIPT "${CMAKE_CURRENT_BINARY_DIR}/svlang_sdk_c.map")
  file(WRITE "${_SVSDK_VERSION_SCRIPT}"
    "SVSDK_1.0 {\n"
    "  global:\n"
    "    svsdk_*;\n"
    "  local:\n"
    "    *;\n"
    "};\n"
  )
  target_link_options(svlang_sdk_c PRIVATE
    "LINKER:--version-script=${_SVSDK_VERSION_SCRIPT}"
    "LINKER:--exclude-libs,ALL"
  )
endif()
