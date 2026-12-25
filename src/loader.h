/* Load programs, kernels and other files into RAM. */
#ifndef G6_LOADER_H
#define G6_LOADER_H

#include <stddef.h>

#include "mem/bus.h"

/*
 * ELF64 AArch64 executables are placed by their program headers; any other
 * file is copied to raw_addr. Returns false after printing a message.
 */
bool load_image(struct bus *bus, const char *path, uint64_t raw_addr, uint64_t *entry);

/* A whole file in a new buffer, or NULL after printing a message. */
unsigned char *read_file(const char *path, size_t *len);

/* Copy a file to addr. *end is the first address after it. */
bool load_blob(struct bus *bus, const char *path, uint64_t addr, uint64_t *end);

/* An arm64 Linux Image. *end includes its uninitialised memory. */
bool load_linux(struct bus *bus, const char *path, uint64_t *entry, uint64_t *end);

#endif
