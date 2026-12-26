/* Big areas of host memory that may be backed by huge pages. */
#ifndef G6_HUGEPAGE_H
#define G6_HUGEPAGE_H

#include <stddef.h>

/*
 * Zeroed memory, as from mmap() with MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE plus flags: it takes
 * no space until something is written. It starts at a multiple of 2 MB and the kernel is asked to
 * use 2 MB pages for it where that can be done, so a core finds the guest's memory and its own
 * tables with fewer misses in the host's TLB. Where huge pages are not there, this is plain
 * memory. NULL if there is none. Free it with munmap() and the same size.
 */
void *huge_map(size_t size, int prot, int flags);

#endif
