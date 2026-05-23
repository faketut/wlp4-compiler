cmake_minimum_required(VERSION 3.16)
project(wlp4-compiler CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

add_compile_options(-Wall -Wextra -Wpedantic)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  if(WLP4_WERROR)
    add_compile_options(-Werror)
  endif()
endif()

set(WLP4_TOOLS wlp4scan wlp4parse wlp4type wlp4gen)
foreach(tool IN LISTS WLP4_TOOLS)
  add_executable(${tool} src/${tool}.cc)
  set_target_properties(${tool} PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
endforeach()

enable_testing()
add_test(
  NAME regression
  COMMAND bash "${CMAKE_SOURCE_DIR}/scripts/run-tests.sh"
  WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
