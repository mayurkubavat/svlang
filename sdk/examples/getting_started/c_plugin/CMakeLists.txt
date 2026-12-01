cmake_minimum_required(VERSION 3.28)
project(svlang_c_plugin_example LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

find_package(svlang-sdk CONFIG REQUIRED)

add_executable(custom_plugin custom_plugin.c)
target_link_libraries(custom_plugin PRIVATE sv::sdk_c)
target_compile_options(custom_plugin PRIVATE -Wall -Wextra -Wpedantic -Werror)
