cmake_minimum_required(VERSION 3.20)
project(tensorg6 C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_EXTENSIONS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

add_library(g6core STATIC
  src/loader.c
  src/fdt.c
  src/tree.c
  src/sha256.c
  src/aes.c
  src/mem/bus.c
  src/mem/hugepage.c
  src/mem/mmu.c
  src/soc/uart.c
  src/soc/ufs.c
  src/soc/rpmb.c
  src/soc/titan.c
  src/soc/bootloader.c
  src/soc/console.c
  src/soc/disk.c
  src/soc/display.c
  src/soc/input.c
  src/soc/net.c
  src/soc/virtio.c
  src/soc/vnc.c
  src/soc/gic.c
  src/soc/gicv.c
  src/soc/ffa.c
  src/soc/psci.c
  src/soc/secure.c
  src/soc/trusty.c
  src/soc/frequencies.c
  src/soc/thermal.c
  src/soc/statistics.c
  src/soc/gia.c
  src/soc/mailbox.c
  src/soc/cpm.c
  src/soc/gsa.c
  src/soc/logs.c
  src/soc/smmu.c
  src/soc/spmi.c
  src/soc/sst.c
  src/soc/phone.c
  src/soc/machine.c
  src/soc/tensor_g6.c
  src/cpu/cpu.c
  src/cpu/a64_table.c
  src/cpu/dp_imm.c
  src/cpu/dp_reg.c
  src/cpu/branch.c
  src/cpu/pauth.c
  src/cpu/pmu.c
  src/cpu/amu.c
  src/cpu/mte.c
  src/cpu/sysreg.c
  src/cpu/ldst.c
  src/cpu/mops.c
  src/cpu/fp.c
  src/cpu/fast.c
  src/cpu/jit.c
  src/cpu/fpscalar.c
  src/cpu/simd.c
  src/cpu/sme.c
  src/cpu/sme_array.c
  src/cpu/sme_multi.c
  src/cpu/sve.c
  src/cpu/sve_fp.c
  src/cpu/sve_mem.c
  src/cpu/sve_perm.c
  src/cpu/sve_pred.c
  src/cpu/crypto.c)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
  target_sources(g6core PRIVATE src/cpu/fastsimd.c)
  set_source_files_properties(src/cpu/fastsimd.c PROPERTIES COMPILE_OPTIONS "-mavx2;-mfma;-maes")
  set_source_files_properties(src/cpu/fast.c PROPERTIES COMPILE_DEFINITIONS G6_HOST_SIMD)
endif()
target_include_directories(g6core PUBLIC src)
target_compile_options(g6core PUBLIC -Wall -Wextra -Werror)
find_package(Threads REQUIRED)
target_link_libraries(g6core PUBLIC Threads::Threads)

add_executable(g6emu src/main.c)
target_link_libraries(g6emu PRIVATE g6core)

# A guest that loops forever must not hang the test run.
set(DART_TESTING_TIMEOUT 120 CACHE STRING "seconds per test")
include(CTest)
add_subdirectory(tests)
