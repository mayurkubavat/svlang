add_executable(sv_base_test test_base.cpp)
target_link_libraries(sv_base_test PRIVATE sv::base)
svlang_apply_strict_cxx(sv_base_test)
add_test(NAME sv_base_test COMMAND sv_base_test)

add_executable(sv_syntax_sema_test test_syntax_sema.cpp)
target_link_libraries(sv_syntax_sema_test PRIVATE sv::sema sv::syntax sv::base)
svlang_apply_strict_cxx(sv_syntax_sema_test)
add_test(NAME sv_syntax_sema_test COMMAND sv_syntax_sema_test)

add_executable(sv_ir_rtl_test test_ir_rtl.cpp)
target_link_libraries(sv_ir_rtl_test PRIVATE sv::ir_rtl sv::sema sv::syntax sv::base)
svlang_apply_strict_cxx(sv_ir_rtl_test)
add_test(NAME sv_ir_rtl_test COMMAND sv_ir_rtl_test)

add_executable(sv_power_kdb_test test_power_kdb.cpp)
target_link_libraries(sv_power_kdb_test PRIVATE sv::kdb sv::ir_power sv::ir_rtl sv::sema sv::syntax sv::base)
svlang_apply_strict_cxx(sv_power_kdb_test)
add_test(NAME sv_power_kdb_test COMMAND sv_power_kdb_test)
