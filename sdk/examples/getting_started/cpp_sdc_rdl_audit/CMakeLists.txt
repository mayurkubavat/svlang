cmake_minimum_required(VERSION 3.25)
project(svlang_sdk_cpp_sdc_rdl_audit LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(svlang-sdk 0.7 CONFIG REQUIRED)

add_executable(sdc_rdl_drift_audit sdc_rdl_drift_audit.cpp)
target_link_libraries(sdc_rdl_drift_audit PRIVATE sv::sdk)
if(NOT MSVC)
  target_compile_options(sdc_rdl_drift_audit PRIVATE -Wall -Wextra -Wpedantic -Werror -fno-exceptions -fno-rtti)
endif()
