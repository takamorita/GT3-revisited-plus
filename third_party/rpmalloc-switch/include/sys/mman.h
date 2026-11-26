#pragma once
// For rpmalloc on the Nintendo Switch (CMakeLists.txt, gt3r_rpmalloc): newlib has no mmap. rpmalloc is configured with
// its own span functions (src/app/heap_switch.cpp), so these are never called; they only let its defaults compile.
// sysconf(_SC_PAGESIZE) gives the page size it is configured with.

#include <stddef.h>

#define PROT_READ 0x1
#define PROT_WRITE 0x2
#define MAP_PRIVATE 0x02
#define MAP_ANONYMOUS 0x20
#define MAP_FAILED ((void*)-1)
#define MADV_DONTNEED 4

static inline void* rp_switch_mmap(void* a, size_t s, int p, int f, int fd, long o) {
    (void)a, (void)s, (void)p, (void)f, (void)fd, (void)o;
    return MAP_FAILED;
}
static inline int rp_switch_munmap(void* a, size_t s) {
    (void)a, (void)s;
    return -1;
}
static inline int rp_switch_madvise(void* a, size_t s, int f) {
    (void)a, (void)s, (void)f;
    return 0;
}
static inline long rp_switch_sysconf(int n) {
    (void)n;
    return 4096;
}
#define mmap rp_switch_mmap
#define munmap rp_switch_munmap
#define madvise rp_switch_madvise
#define sysconf rp_switch_sysconf
