add_executable(sv_base_test test_base.cpp)
target_link_libraries(sv_base_test PRIVATE sv::base)
svlang_apply_strict_cxx(sv_base_test)
add_test(NAME sv_base_test COMMAND sv_base_test)
