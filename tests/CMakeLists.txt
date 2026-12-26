find_program(AARCH64_CC aarch64-linux-gnu-gcc)
find_program(QEMU_SYSTEM qemu-system-aarch64)
find_package(Python3 COMPONENTS Interpreter)

add_executable(decode_probe decode_probe.c)
target_link_libraries(decode_probe PRIVATE g6core)
add_test(NAME decode_probe COMMAND decode_probe)

add_executable(secrets secrets.c)
target_link_libraries(secrets PRIVATE g6core)
add_test(NAME secrets COMMAND secrets ${CMAKE_CURRENT_BINARY_DIR}/secrets)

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
    DEPENDS ${source} ${ASM_DIR}/common.inc ${ASM_DIR}/cases.inc ${ASM_DIR}/hyp.inc
            ${ASM_DIR}/link.ld
    VERBATIM)
  add_custom_target(${name} ALL DEPENDS ${name}.elf)
endfunction()

# The optional second argument is the exception level to start at,
# and a third the number of cores.
function(guest_test name)
  set(level ${ARGV1})
  if(NOT level)
    set(level 1)
  endif()
  set(cores ${ARGV2})
  if(NOT cores)
    set(cores 1)
  endif()
  add_test(NAME ${name} COMMAND g6emu -e ${level} -s ${cores} ${CMAKE_CURRENT_BINARY_DIR}/${name}.elf)
  if(QEMU_SYSTEM)
    add_test(NAME ${name}_vs_qemu
      COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/diff/run.sh $<TARGET_FILE:g6emu>
              ${QEMU_SYSTEM} ${CMAKE_CURRENT_BINARY_DIR}/${name}.elf ${level} ${cores})
  endif()
endfunction()

guest_program(hello ${ASM_DIR}/hello.S)
guest_test(hello)
set_tests_properties(hello PROPERTIES PASS_REGULAR_EXPRESSION "hello from Tensor G6")

foreach(name mops system fpstate step)
  guest_program(${name} ${ASM_DIR}/${name}.S)
  guest_test(${name})
endforeach()

foreach(level 2 3)
  guest_program(el${level} ${ASM_DIR}/el${level}.S)
  guest_test(el${level} ${level})
endforeach()

# Bare-metal C programs.
function(guest_c_program name source)
  set(guest_dir ${CMAKE_CURRENT_SOURCE_DIR}/guest)
  add_custom_command(
    OUTPUT ${name}.elf
    COMMAND ${AARCH64_CC} -O2 -Wall -Wextra -Werror -march=armv8.1-a -ffreestanding
            -mgeneral-regs-only -fno-stack-protector -nostdlib -static -no-pie
            -Wl,--build-id=none,--no-warn-rwx-segments ${ARGN}
            -T ${ASM_DIR}/link.ld -o ${name}.elf ${guest_dir}/start.S ${guest_dir}/${source}
    DEPENDS guest/start.S guest/guest.h guest/${source} ${ASM_DIR}/link.ld
    VERBATIM)
  add_custom_target(${name} ALL DEPENDS ${name}.elf)
endfunction()

foreach(seed 1 2 3 4)
  guest_c_program(gic${seed} gic_fuzz.c -DSEED=${seed})
  guest_test(gic${seed})
endforeach()
foreach(seed 1 2 3)
  guest_c_program(gicv${seed} gicv_fuzz.c -DSEED=${seed})
  guest_test(gicv${seed} 2)
endforeach()
foreach(seed 1 2 3 4)
  guest_c_program(mte${seed} mte_fuzz.c -DSEED=${seed})
  guest_test(mte${seed})
endforeach()

foreach(seed 1 2 3)
  guest_c_program(pmu${seed} pmu_fuzz.c -DSEED=${seed})
  guest_test(pmu${seed})
  guest_c_program(pmu_el2_${seed} pmu_fuzz.c -DSEED=${seed}0)
  guest_test(pmu_el2_${seed} 2)
endforeach()

foreach(seed 1 2 3 4)
  guest_c_program(sve${seed} sve_fuzz.c -DSEED=${seed})
  guest_test(sve${seed})
endforeach()

guest_c_program(pauth pauth.c)
guest_test(pauth)
guest_c_program(multicore multicore.c)
guest_test(multicore 1 7)
add_test(NAME multicore_threads COMMAND sh -c
  "$<TARGET_FILE:g6emu> -s 7 multicore.elf > turns; $<TARGET_FILE:g6emu> -j -s 7 multicore.elf | diff turns -")

guest_program(known ${ASM_DIR}/known.S)
add_test(NAME known COMMAND sh -c
  "$<TARGET_FILE:g6emu> known.elf | diff - ${ASM_DIR}/known.expected")

# Boots Linux if tools/build-linux.sh has been run.
set(G6_LINUX_DIR ${CMAKE_BINARY_DIR}/linux CACHE PATH "output of tools/build-linux.sh")
add_custom_command(
  OUTPUT regs
  COMMAND ${AARCH64_CC} -nostdlib -static -o regs ${CMAKE_CURRENT_SOURCE_DIR}/guest/regs.S
  DEPENDS guest/regs.S VERBATIM)
add_custom_command(
  OUTPUT kvm
  COMMAND ${AARCH64_CC} -O2 -Wall -Wextra -Werror -ffreestanding -fno-stack-protector -nostdlib
          -static -o kvm ${CMAKE_CURRENT_SOURCE_DIR}/guest/kvm.c
  DEPENDS guest/kvm.c VERBATIM)
add_custom_command(
  OUTPUT mte_user
  COMMAND ${AARCH64_CC} -O2 -Wall -Wextra -Werror -ffreestanding -fno-stack-protector -nostdlib
          -static -o mte_user ${CMAKE_CURRENT_SOURCE_DIR}/guest/mte_user.c
  DEPENDS guest/mte_user.c VERBATIM)
add_custom_command(
  OUTPUT sme_user
  COMMAND ${AARCH64_CC} -O2 -Wall -Wextra -Werror -ffreestanding -fno-stack-protector -nostdlib
          -static -o sme_user ${CMAKE_CURRENT_SOURCE_DIR}/guest/sme_user.c
  DEPENDS guest/sme_user.c VERBATIM)
add_custom_command(
  OUTPUT perf_user
  COMMAND ${AARCH64_CC} -O2 -Wall -Wextra -Werror -ffreestanding -fno-stack-protector -nostdlib
          -static -o perf_user ${CMAKE_CURRENT_SOURCE_DIR}/guest/perf_user.c
  DEPENDS guest/perf_user.c VERBATIM)
add_custom_command(
  OUTPUT step_user
  COMMAND ${AARCH64_CC} -O2 -Wall -Wextra -Werror -ffreestanding -fno-stack-protector -nostdlib
          -static -o step_user ${CMAKE_CURRENT_SOURCE_DIR}/guest/step_user.c
  DEPENDS guest/step_user.c VERBATIM)
add_custom_target(linux_programs ALL DEPENDS regs kvm mte_user sme_user perf_user step_user)
if(EXISTS ${G6_LINUX_DIR}/Image)
  add_test(NAME linux COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/linux.sh $<TARGET_FILE:g6emu>
           ${G6_LINUX_DIR} ${CMAKE_CURRENT_BINARY_DIR})
  add_test(NAME linux_threads COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/linux.sh $<TARGET_FILE:g6emu>
           ${G6_LINUX_DIR} ${CMAKE_CURRENT_BINARY_DIR})
  set_tests_properties(linux_threads PROPERTIES ENVIRONMENT OPTIONS=-j)
  if(Python3_FOUND)
    add_test(NAME devices COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/devices.py
             $<TARGET_FILE:g6emu> ${G6_LINUX_DIR})
    add_test(NAME devices_threads COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/devices.py
             $<TARGET_FILE:g6emu> ${G6_LINUX_DIR} -j)
    find_program(PASST passt)
    if(PASST)
      add_test(NAME network COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/network.py
               $<TARGET_FILE:g6emu> ${G6_LINUX_DIR})
      add_test(NAME network_threads COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/network.py
               $<TARGET_FILE:g6emu> ${G6_LINUX_DIR} -j)
    endif()
  endif()
else()
  message(STATUS "No Linux image in ${G6_LINUX_DIR}: the boot test is left out")
endif()
set(G6_PIXEL_DIR ${CMAKE_SOURCE_DIR}/images/pixel CACHE PATH "output of tools/get-pixel-kernel.sh")
if(EXISTS ${G6_LINUX_DIR}/Image AND EXISTS ${G6_PIXEL_DIR}/Image)
  add_test(NAME pixel_linux COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/linux.sh $<TARGET_FILE:g6emu>
           ${G6_LINUX_DIR} ${CMAKE_CURRENT_BINARY_DIR} ${G6_PIXEL_DIR})
  add_test(NAME pixel_linux_threads COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/linux.sh $<TARGET_FILE:g6emu>
           ${G6_LINUX_DIR} ${CMAKE_CURRENT_BINARY_DIR} ${G6_PIXEL_DIR})
  set_tests_properties(pixel_linux_threads PROPERTIES ENVIRONMENT OPTIONS=-j)
else()
  message(STATUS "No Pixel kernel in ${G6_PIXEL_DIR}: its boot test is left out")
endif()

if(Python3_FOUND AND QEMU_SYSTEM)
  # Every supported encoding against QEMU.
  set(G6_ISA_COUNT 8 CACHE STRING "instances of each encoding")
  foreach(seed 1 2 3 4)
    add_test(NAME isa${seed}_vs_qemu
      COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/diff/isa.sh $<TARGET_FILE:g6emu>
              --count ${G6_ISA_COUNT} --seed ${seed})
  endforeach()
  # Ordinary numbers, which take the quick way through the host's vector unit.
  add_test(NAME isa_plain_vs_qemu
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/diff/isa.sh $<TARGET_FILE:g6emu> --count 100 --seed 6 --plain
            --match "^(F|SCVTF|UCVTF)")
  # Longer vectors than these cores have outside streaming mode find wrong assumptions.
  foreach(length 256 512)
    add_test(NAME isa_vl${length}_vs_qemu
      COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/diff/isa.sh $<TARGET_FILE:g6emu>
              --count ${G6_ISA_COUNT} --seed 5 --vl ${length})
  endforeach()

  # Random page tables, with and without stage 2.
  foreach(seed 1 2 3 4 5 6)
    add_test(NAME mmu${seed}_vs_qemu
      COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/diff/mmu.sh $<TARGET_FILE:g6emu> --seed ${seed})
  endforeach()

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
  add_test(NAME translated COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/translated.py
           $<TARGET_FILE:g6emu> random1.elf random2.elf random3.elf random4.elf random5.elf
           WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endif()
