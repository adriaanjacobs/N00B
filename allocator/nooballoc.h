#pragma once

#include <NOOB/config.h>

#include <stddef.h>
#include <stdint.h>

#include <atomic>

// global hook of the entire allocator (across all threads)
//  we flip this to `true` once after setup
inline std::atomic<bool> hooked = false;
static_assert(decltype(hooked)::is_always_lock_free); 
// There's many TLS models, but we use the "initial exec" for thread-local n00balloc vars on the fast path here
//  it just means that the data is already assumed to be there during the initial execution of the program (rather than e.g. dlopen)
//  that makes it compile down to a fixed offset from the thread pointer 
//  i _think_ it will fail loudly during dlopen
//      but in general, N00Bloader will already preload N00Balloc, so there's no real scenario where this should not be initial-exec, i think
#define NOOB_FAST_TLS __attribute__((tls_model("initial-exec")))

// per-thread flag whether we are currently inside N00Balloc
inline thread_local bool noob_inside NOOB_FAST_TLS = false;

template<typename T>
T* noob_striptop(T* ptr) {
    return (T*) ((uintptr_t) ptr & (~0ULL >> (64 - NOOB_TOPTAG_START))); 
}

void noob_non_allocating_printf(const char* fmt, ...);

// does this pointer belong to N00B?
bool noob_is_nonnoob(uintptr_t ptr);

void noob_init(size_t max_power, bool* inside);

void* noob_malloc(size_t nbytes);

void noob_free(void* ptr);

void* noob_realloc(void* oldptr, size_t newsize);

void* noob_memalign(size_t alignment, size_t size);

void* noob_calloc(size_t nbytes);

size_t noob_usable_size(void* ptr);

extern "C" void noob_allocate_stacks(void** stack_array, uint8_t lowest_power, uint8_t highest_power);
