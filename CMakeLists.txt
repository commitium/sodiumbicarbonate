cmake_minimum_required(VERSION 3.20)
project(tensorg6 C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_EXTENSIONS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

add_executable(g6emu
  src/main.c
  src/loader.c
  src/mem/bus.c
  src/soc/uart.c
  src/soc/tensor_g6.c
  src/cpu/cpu.c
  src/cpu/dp_imm.c
  src/cpu/dp_reg.c
  src/cpu/branch.c
  src/cpu/ldst.c)
target_include_directories(g6emu PRIVATE src)
target_compile_options(g6emu PRIVATE -Wall -Wextra -Werror)

enable_testing()
add_subdirectory(tests)
