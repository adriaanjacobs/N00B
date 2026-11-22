#pragma once

#include <NOOB/config.h>

#include <stddef.h>
#include <stdint.h>

inline constinit thread_local bool hooked __attribute__((tls_model("initial-exec"))) = false;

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
