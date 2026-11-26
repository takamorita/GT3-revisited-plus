// The C++ heap on the Nintendo Switch: operator new and delete on rpmalloc (third_party/rpmalloc, public domain), which
// gives each thread its own spans. newlib's malloc takes one lock for every call, so threads building models at once
// waited on each other: an opponent's model took 226 ms alone and 2137 ms with four threads. C's malloc stays
// newlib's (what it allocates is freed with free); rpmalloc takes its spans from it, 64 KiB aligned.

#ifdef __SWITCH__

#include "rpmalloc.h"

#include <cstddef>
#include <cstdlib>
#include <malloc.h>
#include <new>

namespace {

void* map_spans(size_t size, size_t* offset) {
    *offset = 0;
    return memalign(64 * 1024, size);
}

void unmap_spans(void* address, size_t, size_t, size_t release) {
    if (release) free(address); // (0: only decommit, which newlib's heap cannot)
}

// A thread's heap goes back at its end, for the next thread to take over with what is still allocated in it.
struct ThreadEnd {
    ~ThreadEnd() { rpmalloc_thread_finalize(1); }
};

inline void ready() {
    static bool initialized = false; // (the first allocation runs before main, on one thread)
    if (!initialized) {
        initialized = true;
        rpmalloc_config_t c{};
        c.memory_map = map_spans;
        c.memory_unmap = unmap_spans;
        c.page_size = 4096;
        rpmalloc_initialize_config(&c);
    }
    if (!rpmalloc_is_thread_initialized()) {
        rpmalloc_thread_initialize();
        thread_local ThreadEnd end;
        (void)end;
    }
}

void* allocate(size_t n) {
    ready();
    return rpmalloc(n ? n : 1);
}

void* allocate(size_t n, std::align_val_t a) {
    ready();
    return rpaligned_alloc(size_t(a), n ? n : 1);
}

} // namespace

void* operator new(size_t n) {
    if (void* p = allocate(n)) return p;
    throw std::bad_alloc();
}
void* operator new[](size_t n) {
    if (void* p = allocate(n)) return p;
    throw std::bad_alloc();
}
void* operator new(size_t n, const std::nothrow_t&) noexcept { return allocate(n); }
void* operator new[](size_t n, const std::nothrow_t&) noexcept { return allocate(n); }
void* operator new(size_t n, std::align_val_t a) {
    if (void* p = allocate(n, a)) return p;
    throw std::bad_alloc();
}
void* operator new[](size_t n, std::align_val_t a) {
    if (void* p = allocate(n, a)) return p;
    throw std::bad_alloc();
}
void* operator new(size_t n, std::align_val_t a, const std::nothrow_t&) noexcept { return allocate(n, a); }
void* operator new[](size_t n, std::align_val_t a, const std::nothrow_t&) noexcept { return allocate(n, a); }

void operator delete(void* p) noexcept { rpfree(p); }
void operator delete[](void* p) noexcept { rpfree(p); }
void operator delete(void* p, size_t) noexcept { rpfree(p); }
void operator delete[](void* p, size_t) noexcept { rpfree(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { rpfree(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { rpfree(p); }
void operator delete(void* p, std::align_val_t) noexcept { rpfree(p); }
void operator delete[](void* p, std::align_val_t) noexcept { rpfree(p); }
void operator delete(void* p, size_t, std::align_val_t) noexcept { rpfree(p); }
void operator delete[](void* p, size_t, std::align_val_t) noexcept { rpfree(p); }
void operator delete(void* p, std::align_val_t, const std::nothrow_t&) noexcept { rpfree(p); }
void operator delete[](void* p, std::align_val_t, const std::nothrow_t&) noexcept { rpfree(p); }

#endif
