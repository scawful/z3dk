add_executable(z3dk_config_test config_test.cc)
target_link_libraries(z3dk_config_test PRIVATE z3dk-core)
target_compile_features(z3dk_config_test PRIVATE cxx_std_20)

add_test(NAME z3dk_config_test COMMAND z3dk_config_test)
