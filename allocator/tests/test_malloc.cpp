// Tests of N00Balloc through the standard malloc API: links against libnooballoc.so, and runs under
//  the n00bloader. `test_malloc [filter]` runs the tests whose name contains `filter`.
#include "harness.h"

#include <NOOB/config.h>
#include <NOOB/memlayout.h>

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <malloc.h>
#include <sys/mman.h>

#include <algorithm>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <vector>

extern "C" const void* noob_striptop(const void* ptr);
extern "C" void noob_allocate_stacks(void** stack_array, uint8_t lowest_power, uint8_t highest_power);
extern "C" void* __libc_malloc(size_t size);

static uintptr_t addr_of(const void* ptr) {
    return (uintptr_t) noob_striptop(ptr);
}

static bool is_noob(const void* ptr) {
    return addr_of(ptr) < NOOB_MAX_ADDR;
}

// defeat allocation elision
static void* volatile sink;
static void* keep(void* ptr) {
    sink = ptr;
    return ptr;
}

static uint64_t pow2_ceil(uint64_t n) {
    uint64_t p = 1;
    while (p < n)
        p <<= 1;
    return p;
}

// the block size N00Balloc uses for a request of `n` bytes
static uint64_t expected_size(size_t n) {
    return pow2_ceil(std::max<size_t>(n + PAD_BY_ONE_BYTE, 16));
}

// the first and last blocks of every arena are never handed out (at least a cache line each)
//  the first ones also hold the arena's metadata, so there may be more of those
static unsigned reserved_blocks(uint64_t size) {
    return std::max<uint64_t>(1, 64 / size);
}

// Everything the memory layout promises about a fresh block of `size` bytes.
static void check_block(void* ptr, uint64_t size) {
    CHECK(ptr);
    uintptr_t addr = addr_of(ptr);
    CHECK(is_noob(ptr));
    CHECK_EQ(malloc_usable_size(ptr), size);
    CHECK_EQ(block_size(extract_power(addr)), size);
    CHECK_EQ(addr % size, 0u);
    CHECK_EQ(extract_offset(addr), 0u);
    unsigned iptag = extract_inpointertag(addr);
    CHECK(iptag >= reserved_blocks(size));
    CHECK(iptag < (1U << TAG_WIDTH) - reserved_blocks(size));
#if NOOB_TAG_POINTERS
    CHECK_EQ(extract_toptag((uintptr_t) ptr), iptag);
    // N00B's dereference check: the whole block can be accessed through this pointer...
    CHECK_EQ(extract_inpointertag(addr + size - 1), iptag);
    // ...but not a single byte of its neighbours
    CHECK(extract_inpointertag(addr - 1) != iptag);
    CHECK(extract_inpointertag(addr + size) != iptag);
    // and N00B's arithmetic check: one past the start/end is still in the same arena
    unsigned arena_shift = extract_power(addr) + TAG_WIDTH;
    CHECK_EQ((addr + size) >> arena_shift, addr >> arena_shift);
    CHECK_EQ((addr - 1) >> arena_shift, addr >> arena_shift);
#else
    CHECK_EQ(extract_toptag((uintptr_t) ptr), 0);
#endif
    // and it's actually there, accessible through the (tagged) pointer
    ((volatile char*) ptr)[0] = 1;
    ((volatile char*) ptr)[size - 1] = 2;
}

TEST(small_sizes) {
    for (size_t n = 0; n <= 70000; n++) {
        void* ptr = malloc(n);
        check_block(ptr, expected_size(n));
        free(ptr);
    }
}

TEST(power_of_two_boundaries) {
    for (uint64_t size = 16; size <= (1ULL << 30); size *= 2) {
        for (size_t n : {size - 1, size, size + 1}) {
            void* ptr = malloc(n);
            check_block(ptr, expected_size(n));
            free(ptr);
        }
    }
}

// fill a few arenas: every block but the reserved ones is handed out exactly once
TEST(every_block_index) {
    for (size_t size : {16, 64, 128, 1024, 65536}) {
        std::vector<void*> ptrs;
        std::set<uintptr_t> addrs;
        std::set<unsigned> iptags;
        for (unsigned i = 0; i < 3 * (1U << TAG_WIDTH); i++) {
            void* ptr = malloc(size - PAD_BY_ONE_BYTE);
            check_block(ptr, size);
            CHECK(addrs.insert(addr_of(ptr)).second);
            iptags.insert(extract_inpointertag(addr_of(ptr)));
            ptrs.push_back(ptr);
        }
        // a contiguous range of blocks is handed out...
        unsigned first = *iptags.begin(), last = *iptags.rbegin();
        CHECK_EQ(iptags.size(), last - first + 1);
        CHECK_EQ(last, (1U << TAG_WIDTH) - 1 - reserved_blocks(size));
        // ...and the metadata at the front takes at most two cache lines (or a single block)
        CHECK(first >= reserved_blocks(size));
        CHECK(first * size <= std::max<uint64_t>(size, 128));
        // ...of its own: no object shares a cache line with it
        CHECK_EQ(first * size % 64, 0u);
        for (auto& ptr : ptrs)
            free(ptr);
    }
}

TEST(freed_blocks_are_reused) {
    void* keep_arena = malloc(16);
    void* ptr = malloc(16);
    free(ptr);
    void* again = malloc(16);
    CHECK_EQ(again, ptr);
    free(again);
    free(keep_arena);
}

// also when they are in an arena that was full
TEST(blocks_of_full_arenas_are_reused) {
    // fill a few arenas: all but the last are full
    std::vector<void*> ptrs;
    for (int i = 0; i < 3 * (1 << TAG_WIDTH); i++)
        ptrs.push_back(malloc(64));
    void* ptr = ptrs[0];
    free(ptr);
    // reused before any new arena is needed
    std::vector<void*> again;
    again.reserve(3 * (1 << TAG_WIDTH)); // (allocated up front: it must not take that block itself)
    bool reused = false;
    for (int i = 0; i < 3 * (1 << TAG_WIDTH) && !reused; i++) {
        again.push_back(malloc(64));
        reused = again.back() == ptr;
    }
    CHECK(reused);
}

static unsigned char pattern(uintptr_t addr, size_t i) {
    return (addr >> 4) * 31 + i * 7 + 1;
}

// the start, the end, and a bit in between is enough to catch overlaps
#define FOR_SAMPLED_BYTES(i, n) for (size_t i = 0; i < (n); i += (i < 64 || i + 64 >= (n)) ? 1 : 997)

static void fill(void* ptr, size_t n) {
    FOR_SAMPLED_BYTES(i, n)
        ((unsigned char*) ptr)[i] = pattern(addr_of(ptr), i);
}

static void verify(void* ptr, size_t n) {
    FOR_SAMPLED_BYTES(i, n)
        CHECK_EQ(((unsigned char*) ptr)[i], pattern(addr_of(ptr), i));
}

TEST(random_no_overlap) {
    std::mt19937_64 rng{42};
    std::map<uintptr_t, std::pair<void*, size_t>> live;    // start -> (ptr, requested size)
    for (int iter = 0; iter < 400000; iter++) {
        if (live.size() < 3000 && (live.empty() || rng() % 100 < 55)) {
            size_t n = random_size(rng, 17);
            void* ptr = rng() % 20 ? malloc(n) : calloc(1, n);
            CHECK(ptr);
            uintptr_t lo = addr_of(ptr), hi = lo + malloc_usable_size(ptr);
            auto next = live.lower_bound(lo);
            CHECK(next == live.end() || next->first >= hi);
            if (next != live.begin()) {
                auto prev = std::prev(next);
                CHECK(prev->first + malloc_usable_size(prev->second.first) <= lo);
            }
            fill(ptr, n);
            live[lo] = {ptr, n};
        } else {
            auto it = live.lower_bound(rng() & ((1ULL << 47) - 1));
            if (it == live.end())
                it = live.begin();
            verify(it->second.first, it->second.second);
            free(it->second.first);
            live.erase(it);
        }
    }
    for (auto& [_, obj] : live) {
        verify(obj.first, obj.second);
        free(obj.first);
    }
}

TEST(calloc_zeroes) {
    std::mt19937_64 rng{7};
    for (size_t n : {1, 16, 40, 48, 100, 1000, 4000, 5000, 65536, 100000, 1 << 20, 3 << 20}) {
        for (int round = 0; round < 3; round++) {
            std::vector<void*> ptrs;
            for (int i = 0; i < 300 && (i < 20 || n < 100000); i++) {
                auto* ptr = (char*) calloc(1, n);
                CHECK(ptr);
                for (size_t j = 0; j < n; j += (n > 4096 ? 509 : 1))
                    CHECK_EQ(ptr[j], 0);
                CHECK_EQ(ptr[n - 1], 0);
                check_block(ptr, expected_size(n));
                // dirty it, for the next round
                memset(ptr, 0xab, malloc_usable_size(ptr));
                ptrs.push_back(ptr);
            }
            // free in random order, to recycle dirty blocks in the next round
            std::shuffle(ptrs.begin(), ptrs.end(), rng);
            for (void* ptr : ptrs)
                free(ptr);
        }
    }
}

// calloc skips zeroing blocks that were never handed out: blocks malloc'ed (and dirtied) and freed in
//  between must not count as such
TEST(calloc_after_malloc) {
    std::mt19937_64 rng{11};
    for (size_t n : {16, 64, 4096}) {
        std::vector<void*> ptrs;
        for (int i = 0; i < 2000; i++) {
            if (!ptrs.empty() && rng() % 4 == 0) {
                // free a random one, so both fresh and recycled blocks are handed out
                std::swap(ptrs[rng() % ptrs.size()], ptrs.back());
                free(ptrs.back());
                ptrs.pop_back();
            }
            bool zeroed = rng() % 2;
            auto* ptr = (char*) (zeroed ? calloc(1, n) : malloc(n));
            if (zeroed)
                for (size_t j = 0; j < n; j++)
                    CHECK_EQ(ptr[j], 0);
            memset(ptr, 0xab, n);
            ptrs.push_back(ptr);
        }
        for (void* ptr : ptrs)
            free(ptr);
    }
}

TEST(realloc_semantics) {
    CHECK(!realloc(malloc(10), 0));
    void* ptr = realloc(nullptr, 10);
    check_block(ptr, expected_size(10));
    // grow step by step, preserving contents
    size_t n = 10;
    fill(ptr, n);
    while (n < (8 << 20)) {
        size_t next = n + n / 3 + 1;
        void* old = ptr;
        uintptr_t old_addr = addr_of(ptr);
        uint64_t old_size = malloc_usable_size(ptr);
        ptr = realloc(ptr, next);
        FOR_SAMPLED_BYTES(i, n)
            CHECK_EQ(((unsigned char*) ptr)[i], pattern(old_addr, i));
        // stays put iff it still fits
        CHECK_EQ((ptr == old), (next + PAD_BY_ONE_BYTE <= old_size));
        if (ptr != old)
            check_block(ptr, expected_size(next));
        n = next;
        fill(ptr, n);
    }
    // shrinking never moves the block
    CHECK_EQ(realloc(ptr, 100), ptr);
    free(ptr);
}

TEST(aligned_allocations) {
    std::mt19937_64 rng{3};
    for (size_t align = 16; align <= (1 << 20); align *= 2) {
        for (int i = 0; i < 50; i++) {
            size_t n = random_size(rng, align > 4096 ? 22 : 16);
            // a power-of-two block, aligned to its size
            uint64_t size = std::max<uint64_t>(align, expected_size(n));
            void* ptr = memalign(align, n);
            check_block(ptr, size);
            free(ptr);
            ptr = aligned_alloc(align, n);
            check_block(ptr, size);
            free(ptr);
            ptr = nullptr;
            CHECK_EQ(posix_memalign(&ptr, align, n), 0);
            check_block(ptr, size);
            free(ptr);
        }
    }
    void* ptr = valloc(5000);
    CHECK_EQ(addr_of(ptr) % 4096, 0u);
    free(ptr);

    struct alignas(256) Big { char c[300]; };
    auto big = std::make_unique<Big>();
    CHECK_EQ(addr_of(big.get()) % 256, 0u);
    CHECK(is_noob(big.get()));
}

// requests whose size computation overflows fail with ENOMEM, rather than returning a small block
TEST(overflow_checks) {
    errno = 0;
    CHECK(!keep(calloc(SIZE_MAX / 2, 3)));
    CHECK_EQ(errno, ENOMEM);
    errno = 0;
    CHECK(!keep(calloc(1ULL << 33, 1ULL << 33)));
    CHECK_EQ(errno, ENOMEM);

    void* ptr = malloc(10);
    errno = 0;
    CHECK(!reallocarray(ptr, SIZE_MAX / 2, 3));
    CHECK_EQ(errno, ENOMEM);
    // the original block is still there
    ptr = reallocarray(ptr, 10, 10);
    check_block(ptr, expected_size(100));
    free(ptr);
}

TEST(aligned_api_edge_cases) {
    // bad alignments
    void* ptr = nullptr;
    CHECK_EQ(posix_memalign(&ptr, 12, 100), EINVAL);
    CHECK_EQ(posix_memalign(&ptr, 0, 100), EINVAL);
    CHECK_EQ(posix_memalign(&ptr, 4, 100), EINVAL);    // not a multiple of sizeof(void*)
    CHECK(!ptr);
    for (size_t align : {0, 3, 24, 100}) {
        errno = 0;
        CHECK(!keep(memalign(align, 100)));
        CHECK_EQ(errno, EINVAL);
        errno = 0;
        CHECK(!keep(aligned_alloc(align, 100)));
        CHECK_EQ(errno, EINVAL);
    }

    // size 0 still gets a block, like malloc(0)
    ptr = memalign(64, 0);
    check_block(ptr, std::max<uint64_t>(64, expected_size(0)));
    free(ptr);
    ptr = nullptr;
    CHECK_EQ(posix_memalign(&ptr, 64, 0), 0);
    check_block(ptr, std::max<uint64_t>(64, expected_size(0)));
    free(ptr);

    // pvalloc rounds up to whole pages
    ptr = pvalloc(5000);
    check_block(ptr, expected_size(8192));
    free(ptr);
}

TEST(libc_internals) {
    char* dup = strdup("hello");
    CHECK(is_noob(dup));
    CHECK(!strcmp(dup, "hello"));
    free(dup);

    char* str = nullptr;
    CHECK(asprintf(&str, "%d-%s", 42, "abc") > 0);
    CHECK(is_noob(str));
    CHECK(!strcmp(str, "42-abc"));
    free(str);

    // stdio buffers & getline, which the kernel reads into through tagged pointers
    FILE* f = fopen("/proc/self/maps", "r");
    CHECK(f);
    char* line = nullptr;
    size_t cap = 0;
    int lines = 0;
    while (getline(&line, &cap, f) > 0)
        lines++;
    CHECK(lines > 5);
    CHECK(is_noob(line));
    free(line);
    fclose(f);

    DIR* dir = opendir("/proc/self");
    CHECK(dir);
    int entries = 0;
    while (readdir(dir))
        entries++;
    CHECK(entries > 10);
    closedir(dir);

    void* lib = dlopen("libm.so.6", RTLD_NOW);
    CHECK(lib);
    auto cos = (double (*)(double)) dlsym(lib, "cos");
    CHECK(cos && cos(0) == 1.0);
    dlclose(lib);

    std::map<std::string, std::vector<int>> map;
    for (int i = 0; i < 20000; i++)
        map[std::to_string(i % 1000) + " is a long enough key to not be inlined"].push_back(i);
    for (auto& [key, vec] : map) {
        CHECK(is_noob(key.data()));
        CHECK(is_noob(vec.data()));
        CHECK_EQ(vec.size(), 20u);
    }
}

TEST(fork_child_allocates) {
    std::vector<void*> ptrs;
    for (int i = 0; i < 1000; i++)
        ptrs.push_back(malloc(i));
    pid_t pid = fork();
    if (pid == 0) {
        for (void* ptr : ptrs)
            free(ptr);
        for (int i = 0; i < 100000; i++)
            free(keep(malloc(i % 5000)));
        _exit(0);
    }
    int status;
    CHECK_EQ(waitpid(pid, &status, 0), pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    for (void* ptr : ptrs)
        free(ptr);
}

// freed by libexit_helper.so's static destructor, which runs after N00Balloc's
extern void* free_at_exit;

// the program allocates and frees while it exits, after N00Balloc's static destructors ran
//  (e.g. a library that was set up before N00Balloc, and so is torn down after it)
TEST(allocate_during_exit) {
    pid_t pid = fork();
    if (pid == 0) {
        free_at_exit = malloc(64);
        exit(0); // (not _exit: this runs the static destructors)
    }
    int status;
    CHECK_EQ(waitpid(pid, &status, 0), pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

TEST(too_large) {
    // the largest block size is still N00B's...
    void* ptr = malloc(NOOB_MAX_ALLOC_SIZE - PAD_BY_ONE_BYTE);
    check_block(ptr, NOOB_MAX_ALLOC_SIZE);
    free(ptr);
    // ...anything larger is glibc's (which may well fail)
    ptr = keep(malloc(NOOB_MAX_ALLOC_SIZE + 1));
    CHECK(!ptr || !is_noob(ptr));
    free(ptr);
    ptr = keep(calloc(1, NOOB_MAX_ALLOC_SIZE + 1));
    CHECK(!ptr || !is_noob(ptr));
    free(ptr);
    ptr = keep(memalign(64, NOOB_MAX_ALLOC_SIZE + 1));
    CHECK(!ptr || !is_noob(ptr));
    free(ptr);
    volatile size_t huge_align = NOOB_MAX_ALLOC_SIZE * 2;
    ptr = keep(memalign(huge_align, 64));
    CHECK(!ptr || !is_noob(ptr));
    free(ptr);

    // requests nobody can serve fail with ENOMEM
    errno = 0;
    CHECK(!keep(malloc(SIZE_MAX / 2)));
    CHECK_EQ(errno, ENOMEM);
    errno = 0;
    CHECK(!keep(calloc(1, SIZE_MAX / 2)));
    CHECK_EQ(errno, ENOMEM);
    errno = 0;
    CHECK(!keep(memalign(64, SIZE_MAX / 2)));
    CHECK_EQ(errno, ENOMEM);
    ptr = nullptr;
    CHECK_EQ(posix_memalign(&ptr, 64, SIZE_MAX / 2), ENOMEM);
    CHECK(!ptr);

    // growing a N00B block beyond the largest block size moves it to glibc
    ptr = malloc(100);
    fill(ptr, 100);
    uintptr_t old_addr = addr_of(ptr);
    void* grown = realloc(ptr, NOOB_MAX_ALLOC_SIZE + 1);
    if (grown) {
        CHECK(!is_noob(grown));
        FOR_SAMPLED_BYTES(i, 100)
            CHECK_EQ(((unsigned char*) grown)[i], pattern(old_addr, i));
        free(grown);
    } else {
        free(ptr);
    }
}

// e.g. allocated before N00Balloc was initialized, or too large for it
TEST(glibc_pointers) {
    auto* ptr = (char*) __libc_malloc(100);
    CHECK(!is_noob(ptr));
    CHECK(malloc_usable_size(ptr) >= 100);
    memset(ptr, 1, 100);
    // stays glibc's when reallocated
    ptr = (char*) realloc(ptr, 1000);
    CHECK(!is_noob(ptr));
    CHECK_EQ(ptr[99], 1);
    ptr = (char*) realloc(ptr, 10);
    CHECK(!is_noob(ptr));
    CHECK_EQ(ptr[9], 1);
    free(ptr);
    CHECK(!realloc(__libc_malloc(10), 0));
    CHECK_EQ(malloc_usable_size(nullptr), 0u);
}

static void* stacks[64];
static constexpr unsigned lowest_stack = std::max(4, NOOB_MIN_POWER), highest_stack = 20;

TEST(stacks_are_mapped) {
    noob_allocate_stacks(stacks, lowest_stack, highest_stack);
    for (unsigned power = lowest_stack; power <= highest_stack; power++) {
        uintptr_t stack = (uintptr_t) stacks[power];
        CHECK_EQ(extract_power(stack), power);
        CHECK_EQ(extract_toptag(stack), 0);
        CHECK_EQ(stack % NOOB_STACK_SIZE, 0u);
        ((volatile char*) stack)[0] = 1;
        ((volatile char*) stack)[NOOB_STACK_SIZE - 0x1001] = 1;
        // and the heap does not overlap it
        void* ptr = malloc(1ULL << power);
        uintptr_t addr = addr_of(ptr);
        CHECK(addr + (1ULL << power) <= stack || addr >= stack + NOOB_STACK_SIZE);
        free(ptr);
    }
}

TEST(stack_guard_page) {
    noob_allocate_stacks(stacks, lowest_stack, highest_stack);
    expect_death([] {
        ((volatile char*) stacks[lowest_stack])[NOOB_STACK_SIZE - 1] = 1;
    }, "", SIGSEGV);
}

// N00Balloc keeps the loader's reservation of the N00B region, so nobody else can map memory there
//  (it would decode as N00B memory)
TEST(region_stays_reserved) {
    keep(malloc(100));
    for (unsigned power : {4u, 10u, 20u, 30u}) {
        void* hint = (void*) (size_region_base(power) + size_region_size() / 2);
        void* ptr = mmap(hint, 0x1000, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
        CHECK(ptr != MAP_FAILED);
        CHECK(!is_noob(ptr));
        munmap(ptr, 0x1000);
    }
    // the parts of the region we don't use are still inaccessible
    expect_death([] {
        ((volatile char*) size_region_base(10) + size_region_size() / 2)[0] = 1;
    }, "", SIGSEGV);
}

TEST(double_free) {
    expect_death([] {
        keep(malloc(24));   // keeps the arena alive
        void* ptr = malloc(24);
        free(ptr);
        free(ptr);
    }, "Double free!");
}

TEST(invalid_free) {
    expect_death([] {
        void* ptr = malloc(100);
        free((char*) ptr + 16);
    }, "extract_offset");
#if NOOB_TAG_POINTERS && !COUNT_NOOB_FAILURES
    expect_death([] {
        void* ptr = malloc(100);
        void* next = malloc(100);
        // a pointer to `next`, derived from `ptr` (so with `ptr`'s toptag)
        free((char*) ptr + (addr_of(next) - addr_of(ptr)));
    }, "freed_pointer_in_bounds");
#endif
}

// a pointer to the block at `addr`, as N00Balloc would have handed it out
static void* tagged(uintptr_t addr) {
#if NOOB_TAG_POINTERS
    addr |= (uintptr_t) extract_inpointertag(addr) << NOOB_TOPTAG_START;
#endif
    return (void*) addr;
}

// the reserved first and last blocks of an arena are never handed out, so cannot be freed
//  (the first ones hold the arena's metadata, which would be handed out next)
TEST(free_reserved_block) {
    for (size_t size : {16, 4096}) {
        uintptr_t addr = addr_of(malloc(size - PAD_BY_ONE_BYTE));
        size_t arena_size = single_arena_size(extract_power(addr));
        uintptr_t arena = addr & ~(arena_size - 1);
        uintptr_t last = arena + arena_size - size;
        expect_death([&] { free(tagged(arena)); }, "reserved");
        expect_death([&] { free(tagged(last)); }, "reserved");
        expect_death([&] { keep(realloc(tagged(arena), 1)); }, "reserved");
    }
}

// a block in an existing arena that was never handed out
TEST(free_unallocated_block) {
    void* ptr = malloc(16);
    expect_death([&] { free(tagged(addr_of(ptr) + 16 * 8)); }, "Double free");
}

// a N00B address no arena covers
TEST(free_outside_arenas) {
    uintptr_t power = extract_power(addr_of(malloc(16)));
    uintptr_t far = size_region_base(power) + size_region_size() / 2;
    expect_death([&] { free(tagged(far)); }, "Cannot find block");
    // below the first arena (the region start holds the N00B stack, if any)
    expect_death([&] { free(tagged(size_region_base(power))); }, "Cannot find block");
}

// realloc checks its argument like free does, even when the block doesn't need to move
TEST(realloc_invalid_pointer) {
    expect_death([] {
        void* ptr = malloc(100);
        keep(realloc((char*) ptr + 16, 10));
    }, "extract_offset");
#if NOOB_TAG_POINTERS && !COUNT_NOOB_FAILURES
    expect_death([] {
        void* ptr = malloc(100);
        void* next = malloc(100);
        keep(realloc((char*) ptr + (addr_of(next) - addr_of(ptr)), 10));
    }, "freed_pointer_in_bounds");
#endif
    expect_death([] {
        void* ptr = malloc(100);
        free(ptr);
        keep(realloc(ptr, 10));
    }, "Double free");
}

int main(int argc, char** argv) {
    fprintf(stderr, "test_malloc: TW=%d toptag@%d tags=%d\n", TAG_WIDTH, NOOB_TOPTAG_START, NOOB_TAG_POINTERS);
    return run_tests(argc, argv);
}
