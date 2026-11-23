// Multi-threaded tests of N00Balloc through the standard malloc API (see test_malloc.cpp).
//  Objects carry a fill derived from a token, so overlaps and corruption are detected when they are freed.
#include "harness.h"

#include <NOOB/config.h>
#include <NOOB/memlayout.h>

#include <malloc.h>
#include <pthread.h>

#include <algorithm>
#include <functional>
#include <mutex>
#include <random>
#include <vector>

extern "C" const void* noob_striptop(const void* ptr);

static char* mem(void* ptr) {
    return (char*) noob_striptop(ptr);
}

// run `fn(i)` on `n` threads, and wait for them
static void run_threads(int n, const std::function<void(int)>& fn) {
    struct Arg { const std::function<void(int)>* fn; int i; };
    std::vector<pthread_t> threads(n);
    std::vector<Arg> args(n);
    for (int i = 0; i < n; i++) {
        args[i] = {&fn, i};
        CHECK(pthread_create(&threads[i], nullptr, [](void* a) -> void* {
            auto* arg = (Arg*) a;
            (*arg->fn)(arg->i);
            return nullptr;
        }, &args[i]) == 0);
    }
    for (auto& t : threads)
        CHECK(pthread_join(t, nullptr) == 0);
}

struct Obj {
    void* ptr;
    size_t n;
    uint64_t token;
};

static void fill(const Obj& o) {
    char* p = mem(o.ptr);
    for (size_t i = 0; i < o.n; i += (i < 32 || i + 32 >= o.n) ? 1 : 251)
        p[i] = (char) (o.token * 131 + i);
}

static void verify(const Obj& o) {
    char* p = mem(o.ptr);
    for (size_t i = 0; i < o.n; i += (i < 32 || i + 32 >= o.n) ? 1 : 251)
        CHECK_EQ(p[i], (char) (o.token * 131 + i));
}

static Obj make(std::mt19937_64& rng) {
    Obj o;
    o.n = random_size(rng, 14);
    o.ptr = rng() % 10 ? malloc(o.n) : calloc(1, o.n);
    CHECK(o.ptr);
    CHECK(malloc_usable_size(o.ptr) >= o.n);
    o.token = rng();
    fill(o);
    return o;
}

static void release(const Obj& o) {
    verify(o);
    free(o.ptr);
}

// other threads allocate from N00Balloc too, not only the main thread
TEST(threads_allocate_from_noob) {
    run_threads(4, [](int) {
        void* ptr = malloc(64);
        CHECK((uintptr_t) mem(ptr) < NOOB_MAX_ADDR);
        free(ptr);
    });
}

// each thread allocates from its own arenas
TEST(threads_use_their_own_arenas) {
    std::mutex lock;
    std::vector<uintptr_t> arenas;
    arenas.reserve(4); // (grown on this thread: freeing across threads isn't supported yet)
    run_threads(4, [&](int) {
        void* ptr = malloc(64);
        std::lock_guard guard{lock};
        uintptr_t addr = (uintptr_t) mem(ptr);
        arenas.push_back(addr >> (extract_power(addr) + TAG_WIDTH));
        // (not freed: a later thread could otherwise reuse this one's allocator... once they are reused)
    });
    std::sort(arenas.begin(), arenas.end());
    CHECK(std::adjacent_find(arenas.begin(), arenas.end()) == arenas.end());
}

// threads that each allocate and free their own objects
TEST(independent_threads) {
    run_threads(16, [](int t) {
        std::mt19937_64 rng(t + 100);
        std::vector<Obj> live;
        for (int i = 0; i < 100000; i++) {
            if (live.size() < 2000 && (live.empty() || rng() % 2)) {
                live.push_back(make(rng));
            } else {
                size_t idx = rng() % live.size();
                release(live[idx]);
                live[idx] = live.back();
                live.pop_back();
            }
        }
        for (auto& o : live)
            release(o);
    });
}

// many threads creating arenas at the same time must get distinct memory
TEST(concurrent_arena_creation) {
    std::mutex lock;
    std::vector<std::pair<uintptr_t, size_t>> blocks;
    blocks.reserve(16 * 200); // (grown on this thread: freeing across threads isn't supported yet)
    run_threads(16, [&](int t) {
        std::vector<std::pair<uintptr_t, size_t>> mine;
        for (int i = 0; i < 200; i++) {
            size_t n = (size_t) 1 << (12 + (t + i) % 10);
            void* ptr = malloc(n);
            CHECK(ptr);
            memset(mem(ptr), t, 64);
            mine.push_back({(uintptr_t) mem(ptr), malloc_usable_size(ptr)});
        }
        std::lock_guard guard{lock};
        blocks.insert(blocks.end(), mine.begin(), mine.end());
    });
    std::sort(blocks.begin(), blocks.end());
    for (size_t i = 1; i < blocks.size(); i++)
        CHECK(blocks[i - 1].first + blocks[i - 1].second <= blocks[i].first);
}

// FIXME: not supported yet, so it must fail loudly (rather than corrupt the other thread's arena)
TEST(free_from_another_thread) {
    expect_death([] {
        void* ptr = malloc(64);
        run_threads(1, [&](int) { free(ptr); });
    }, "Not supported yet: a block of another thread");
    expect_death([] {
        void* ptr = malloc(64);
        run_threads(1, [&](int) { free(realloc(ptr, 32)); });
    }, "Not supported yet: a block of another thread");
}

int main(int argc, char** argv) {
    return run_tests(argc, argv);
}
