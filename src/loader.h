/* Load a program into RAM. */
#ifndef G6_LOADER_H
#define G6_LOADER_H

#include "mem/bus.h"

/*
 * ELF64 AArch64 executables are placed by their program headers; any other
 * file is copied to raw_addr. Returns false after printing a message.
 */
bool load_image(struct bus *bus, const char *path, uint64_t raw_addr, uint64_t *entry);

#endif
