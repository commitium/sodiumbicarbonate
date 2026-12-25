/* The device tree handed to a Linux kernel: built here, or a Pixel's own. */
#ifndef G6_FDT_H
#define G6_FDT_H

#include <stddef.h>
#include <stdint.h>

#include "soc/machine.h"

/* The virt board's. Returns the size, or 0 if it does not fit. initrd_end 0: no initrd. */
size_t fdt_build(const struct machine *m, uint8_t *buf, size_t size, const char *cmdline,
                 uint64_t initrd_start, uint64_t initrd_end);

/*
 * Copy a Tensor G6 device tree, filling in what the bootloader would: memory
 * size, initrd and command line (NULL keeps the tree's own). Unless the machine
 * has the rest of the phone too, the console is changed to work without clock, reset, power and pin control firmware.
 * Returns the new size, or 0 if the tree is damaged or does not fit.
 */
size_t fdt_patch(const struct machine *m, const uint8_t *in, size_t len, uint8_t *buf,
                 size_t size, const char *cmdline, uint64_t initrd_start, uint64_t initrd_end);

#endif
