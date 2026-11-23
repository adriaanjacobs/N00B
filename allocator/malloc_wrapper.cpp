#include "nooballoc.h"

#include <NOOB/config.h>

#include <errno.h>
#include <malloc.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <dlfcn.h>

#include <bit>
#include <functional>
#include <type_traits>
#include <iostream>

#define DLSYM(handle, funcname) ({                                                                  \
    dlerror(); /* clear dlsym errors  */                                                            \
    decltype(funcname)* _func = reinterpret_cast<decltype(funcname)*>(dlsym(handle, #funcname));    \
    if (const char* error = dlerror()) {                                                            \
        fprintf(stderr, "dlsym: %s\n", error);                                                      \
        exit(-1);                                                                                   \
    }                                                                                               \
    _func;                                                                                          \
})

#define LAZY_DLSYM_FN(func)                         \
    static decltype(func)* func##_fn () {           \
        static auto fn = DLSYM(RTLD_NEXT, func);    \
        return fn;                                  \
    }

LAZY_DLSYM_FN(malloc_usable_size);

struct inside_noob_scope {
    inside_noob_scope () {
        assert(!noob_inside); // flag recursive noob entries
        noob_inside = true;
    }

    ~inside_noob_scope () {
        assert(noob_inside);
        noob_inside = false;
    }
};

#define IF_NOT_N00BALLOC(expr)             \
    if (!hooked || noob_inside)         \
        return expr;                    \
    inside_noob_scope guard{};

template<typename Func, typename... Args>
std::invoke_result_t<Func, Args...> 
logged_call(const char* funcname, Func&& f, Args&&... args) {
    std::cerr << funcname << "(";
    ((std::cerr << std::forward<Args>(args) << ","), ...);
    std::cerr << ")";
    // handle void-returning functions
    if constexpr (std::is_same_v<std::invoke_result_t<Func, Args...>, void>) {
        std::cerr << "\n";
        return std::invoke(std::forward<Func>(f), std::forward<Args>(args)...);
    } else {
        auto&& result = std::invoke(std::forward<Func>(f), std::forward<Args>(args)...);
        std::cerr << " -> " << result << "\n";
        return result;
    }
}

#define DO_LOGGING 0

#if DO_LOGGING
#define LOGGED_CALL(func, ...) logged_call(#func, func, __VA_ARGS__)
#else
#define LOGGED_CALL(func, ...) func(__VA_ARGS__)
#endif

extern "C" {

// for use by applications that (exceptionally) need to strip top bits
//  not a security hole -> top bits still have to match in-pointer bits during deref
//  helpful to avoid adversarial edge cases, e.g., gcc's GGC implementation
const void* noob_striptop(const void* ptr) {
    // force the c++ version
    return noob_striptop<const void>(ptr);
}

static void* fail_with(int err) {
    errno = err;
    return NULL;
}

// `nbytes` plus the one-past-the-end byte (if configured), or false if that overflows
static bool pad_size(size_t nbytes, size_t* out) {
    return !__builtin_add_overflow(nbytes, PAD_BY_ONE_BYTE, out);
}

decltype(malloc) __libc_malloc;
void* malloc(size_t nbytes) {
    IF_NOT_N00BALLOC(__libc_malloc(nbytes));
    if (!pad_size(nbytes, &nbytes))
        return fail_with(ENOMEM);
    if (nbytes > NOOB_MAX_ALLOC_SIZE)
        return __libc_malloc(nbytes);
    return LOGGED_CALL(noob_malloc, nbytes);
}

decltype(free) __libc_free;
void free(void* ptr) {
    // e.g. allocated before N00Balloc was initialized, or too large for it
    if (noob_is_nonnoob((uintptr_t) ptr))
        return __libc_free(ptr);
    IF_NOT_N00BALLOC(__libc_free(ptr));
    return LOGGED_CALL(noob_free, ptr);
}

decltype(realloc) __libc_realloc;
void* realloc(void* oldptr, size_t newsize) {
    // glibc's blocks stay glibc's. 
    // i don't wanna deal with the weird potential performance instability of moving them
    // maybe, technically, this is a massaging hole, since attackers could realloc until it gets "unprotected"
    //  and then shrink it back, and now it's unprotected
    if (oldptr && noob_is_nonnoob((uintptr_t) oldptr))
        return __libc_realloc(oldptr, newsize);
    IF_NOT_N00BALLOC(__libc_realloc(oldptr, newsize));
    // (realloc to 0 bytes frees)
    if (newsize && !pad_size(newsize, &newsize))
        return fail_with(ENOMEM);
    if (newsize > NOOB_MAX_ALLOC_SIZE) {
        // grows beyond our largest supported size: move it to glibc
        void* newptr = __libc_malloc(newsize);
        if (newptr && oldptr) {
            memcpy(newptr, noob_striptop(oldptr), noob_usable_size(oldptr));
            noob_free(oldptr);
        }
        return newptr;
    }
    return LOGGED_CALL(noob_realloc, oldptr, newsize);
}

void* reallocarray (void *ptr, size_t nmemb, size_t size) {
    size_t nbytes;
    if (__builtin_mul_overflow(nmemb, size, &nbytes))
        return fail_with(ENOMEM);
    return realloc(ptr, nbytes);
}

// the other aligned allocation functions all end up here
decltype(memalign) __libc_memalign;
void* memalign(size_t alignment, size_t size) {
    IF_NOT_N00BALLOC(__libc_memalign(alignment, size));
    if (std::popcount(alignment) != 1)
        return fail_with(EINVAL);
    if (!pad_size(size, &size))
        return fail_with(ENOMEM);
    if (size > NOOB_MAX_ALLOC_SIZE || alignment > NOOB_MAX_ALLOC_SIZE)
        return __libc_memalign(alignment, size);
    return LOGGED_CALL(noob_memalign, alignment, size);
}

void* valloc (size_t size) {
    return memalign(0x1000, size);
}

void* pvalloc (size_t size) {
    // round up to whole pages
    if (size > SIZE_MAX - 0xfff)
        return fail_with(ENOMEM);
    return memalign(0x1000, __builtin_align_up(size, 0x1000));
}

void* aligned_alloc (size_t alignment, size_t size) {
    return memalign(alignment, size);
}

int posix_memalign (void **memptr, size_t alignment, size_t size) {
    if (alignment % sizeof(void*) != 0 || std::popcount(alignment) != 1)
        return EINVAL;
    void* ptr = memalign(alignment, size);
    if (!ptr)
        return ENOMEM;
    *memptr = ptr;
    return 0;
}

decltype(calloc) __libc_calloc;
void* calloc(size_t nmemb, size_t size) {
    IF_NOT_N00BALLOC(__libc_calloc(nmemb, size));
    size_t nbytes;
    if (__builtin_mul_overflow(nmemb, size, &nbytes) || !pad_size(nbytes, &nbytes))
        return fail_with(ENOMEM);
    if (nbytes > NOOB_MAX_ALLOC_SIZE)
        return __libc_calloc(nmemb, size);
    return LOGGED_CALL(noob_calloc, nbytes);
}

size_t malloc_usable_size(void* ptr) {
    if (!ptr || noob_is_nonnoob((uintptr_t) ptr))
        return malloc_usable_size_fn()(ptr);
    IF_NOT_N00BALLOC(malloc_usable_size_fn()(ptr));
    return LOGGED_CALL(noob_usable_size, ptr);
}

}
