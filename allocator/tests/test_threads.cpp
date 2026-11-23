// Multi-threaded tests of N00Balloc through the standard malloc API (see test_malloc.cpp).
//  Objects carry a fill derived from a token, so overlaps and corruption are detected when they are freed.
#include "harness.h"

#include <NOOB/config.h>
#include <NOOB/memlayout.h>

#include <malloc.h>
#include <pthread.h>

#include <algorithm>
#include <atomic>
#include <deque>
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

// (only the first `prefix` bytes, e.g. those that survived a realloc)
static void verify(const Obj& o, size_t prefix = SIZE_MAX) {
    char* p = mem(o.ptr);
    for (size_t i = 0; i < std::min(o.n, prefix); i += (i < 32 || i + 32 >= o.n) ? 1 : 251)
        CHECK_EQ(p[i], (char) (o.token * 131 + i));
}

static Obj make(std::mt19937_64& rng, unsigned max_log2 = 14) {
    Obj o;
    o.n = random_size(rng, max_log2);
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

// a mutex-protected queue of objects, to pass them between threads
struct Queue {
    std::mutex lock;
    std::deque<Obj> objs;

    void push(const Obj& o) {
        std::lock_guard guard{lock};
        objs.push_back(o);
    }

    bool pop(Obj& o) {
        std::lock_guard guard{lock};
        if (objs.empty())
            return false;
        o = objs.front();
        objs.pop_front();
        return true;
    }
};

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

// a block freed by another thread is reused by the thread that allocated it
TEST(remote_frees_are_reused) {
    void* ptr = malloc(64);
    uintptr_t addr = (uintptr_t) mem(ptr);
    run_threads(1, [&](int) { free(ptr); });
    // (at the latest when its arena fills up)
    std::vector<void*> ptrs;
    bool reused = false;
    for (int i = 0; i < (1 << TAG_WIDTH) && !reused; i++) {
        ptrs.push_back(malloc(64));
        reused = (uintptr_t) mem(ptrs.back()) == addr;
    }
    CHECK(reused);
    for (auto p : ptrs)
        free(p);
}

// objects allocated by some threads, freed by others
TEST(producer_consumer) {
    for (int round = 0; round < 3; round++) {
        Queue queue;
        std::atomic<int> producers_left{4};
        run_threads(8, [&](int t) {
            std::mt19937_64 rng(t + 1000 * round);
            if (t < 4) {
                for (int i = 0; i < 50000; i++)
                    queue.push(make(rng, 12));
                producers_left--;
            } else {
                Obj o;
                while (true) {
                    // (read before popping: once no producer is left, an empty queue stays empty)
                    bool done = producers_left == 0;
                    if (queue.pop(o))
                        release(o);
                    else if (done)
                        break;
                }
            }
        });
    }
}

// two threads that each free the other's objects
TEST(ping_pong) {
    Queue to[2];
    run_threads(2, [&](int t) {
        std::mt19937_64 rng(t);
        for (int i = 0; i < 100000; i++) {
            to[1 - t].push(make(rng, 9));
            Obj o;
            if (to[t].pop(o))
                release(o);
        }
    });
    Obj o;
    for (auto& q : to)
        while (q.pop(o))
            release(o);
}

// objects allocated by one thread, reallocated (grown and shrunk) and freed by others
TEST(realloc_across_threads) {
    Queue queue;
    std::atomic<int> producers_left{2};
    run_threads(4, [&](int t) {
        std::mt19937_64 rng(t);
        if (t < 2) {
            for (int i = 0; i < 20000; i++)
                queue.push(make(rng, 10));
            producers_left--;
        } else {
            Obj o;
            while (true) {
                bool done = producers_left == 0;
                if (!queue.pop(o)) {
                    if (done)
                        break;
                    continue;
                }
                verify(o);
                size_t n = random_size(rng, 12);
                o.ptr = realloc(o.ptr, n);
                CHECK(o.ptr);
                verify(o, n);
                o.n = n;
                fill(o);
                release(o);
            }
        }
    });
}

// a double free is still detected when the frees happen on different threads
//  (like on a single thread: unless the block was handed out again in between)
TEST(double_free_across_threads) {
    // freed by another thread twice
    expect_death([] {
        void* ptr = malloc(48);
        run_threads(1, [&](int) { free(ptr); free(ptr); });
    }, "Double free");
    // freed by another thread, then by the owner
    expect_death([] {
        void* ptr = malloc(48);
        run_threads(1, [&](int) { free(ptr); });
        free(ptr);
    }, "Double free");
}

int main(int argc, char** argv) {
    return run_tests(argc, argv);
}
