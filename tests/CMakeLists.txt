find_program(AARCH64_CC aarch64-linux-gnu-gcc)
find_program(QEMU_SYSTEM qemu-system-aarch64)
find_package(Python3 COMPONENTS Interpreter)

if(NOT AARCH64_CC)
  message(WARNING "aarch64-linux-gnu-gcc not found: guest tests are disabled")
  return()
endif()

set(ASM_DIR ${CMAKE_CURRENT_SOURCE_DIR}/asm)

function(guest_program name source)
  add_custom_command(
    OUTPUT ${name}.elf
    COMMAND ${AARCH64_CC} -nostdlib -static -no-pie -Wl,--build-id=none,--no-warn-rwx-segments
            -march=armv8-a+crc -I${ASM_DIR} -Wa,-I${ASM_DIR}
            -T ${ASM_DIR}/link.ld -o ${name}.elf ${source}
    DEPENDS ${source} ${ASM_DIR}/common.inc ${ASM_DIR}/link.ld
    VERBATIM)
  add_custom_target(${name} ALL DEPENDS ${name}.elf)
endfunction()

function(guest_test name)
  add_test(NAME ${name} COMMAND g6emu ${CMAKE_CURRENT_BINARY_DIR}/${name}.elf)
  if(QEMU_SYSTEM)
    add_test(NAME ${name}_vs_qemu
      COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/diff/run.sh $<TARGET_FILE:g6emu>
              ${QEMU_SYSTEM} ${CMAKE_CURRENT_BINARY_DIR}/${name}.elf)
  endif()
endfunction()

guest_program(hello ${ASM_DIR}/hello.S)
guest_test(hello)
set_tests_properties(hello PROPERTIES PASS_REGULAR_EXPRESSION "hello from Tensor G6")

if(Python3_FOUND AND QEMU_SYSTEM)
  set(G6_RANDOM_SEEDS 20 CACHE STRING "number of random differential tests")
  foreach(seed RANGE 1 ${G6_RANDOM_SEEDS})
    add_custom_command(
      OUTPUT random${seed}.S
      COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/diff/gen_random.py
              ${seed} random${seed}.S
      DEPENDS diff/gen_random.py
      VERBATIM)
    guest_program(random${seed} ${CMAKE_CURRENT_BINARY_DIR}/random${seed}.S)
    add_test(NAME random${seed}_vs_qemu
      COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/diff/run.sh $<TARGET_FILE:g6emu>
              ${QEMU_SYSTEM} ${CMAKE_CURRENT_BINARY_DIR}/random${seed}.elf)
  endforeach()
endif()
