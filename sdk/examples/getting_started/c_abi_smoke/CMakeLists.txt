cmake_minimum_required(VERSION 3.28)
project(svlang_c_abi_smoke LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

find_package(svlang-sdk CONFIG REQUIRED)

add_executable(c_abi_smoke main.c)
target_link_libraries(c_abi_smoke PRIVATE sv::sdk_c)
target_compile_options(c_abi_smoke PRIVATE -Wall -Wextra -Wpedantic -Werror)
