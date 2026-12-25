/* The device tree handed to a Linux kernel. */
#ifndef G6_FDT_H
#define G6_FDT_H

#include <stddef.h>
#include <stdint.h>

#include "soc/machine.h"

/* Returns the size, or 0 if it does not fit. initrd_end 0: no initrd. */
size_t fdt_build(const struct machine *m, uint8_t *buf, size_t size, const char *cmdline,
                 uint64_t initrd_start, uint64_t initrd_end);

#endif
