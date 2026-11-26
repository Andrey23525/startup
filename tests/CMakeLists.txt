add_executable(startup_tests test_main.cpp)
target_link_libraries(startup_tests PRIVATE startup::startup)
target_include_directories(startup_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
target_compile_features(startup_tests PRIVATE cxx_std_23)
set_target_properties(startup_tests PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON)

add_test(NAME startup_unit COMMAND startup_tests)
