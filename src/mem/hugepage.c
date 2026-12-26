#include "mem/hugepage.h"

#include <stdint.h>
#include <sys/mman.h>
#include <unistd.h>

#define HUGE_SIZE ((uintptr_t)2 << 20)

void *huge_map(size_t size, int prot, int flags)
{
    uintptr_t page = (uintptr_t)sysconf(_SC_PAGESIZE), p, at;
    void *m;

    size = (size + page - 1) & ~(page - 1);
    flags |= MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
    /* The kernel only puts a huge page where a whole aligned 2 MB is inside the mapping. */
    m = mmap(NULL, size + HUGE_SIZE, prot, flags, -1, 0);
    if (m == MAP_FAILED) {
        m = mmap(NULL, size, prot, flags, -1, 0);
        return m == MAP_FAILED ? NULL : m;
    }
    p = (uintptr_t)m;
    at = (p + HUGE_SIZE - 1) & ~(HUGE_SIZE - 1);
    if (at > p)
        munmap(m, at - p);
    munmap((void *)(at + size), HUGE_SIZE - (at - p));
#ifdef MADV_HUGEPAGE
    madvise((void *)at, size, MADV_HUGEPAGE);       /* if that fails, this is plain memory */
#endif
    return (void *)at;
}
