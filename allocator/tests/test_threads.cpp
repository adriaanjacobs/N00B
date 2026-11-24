// Multi-threaded tests of N00Balloc through the standard malloc API (see test_malloc.cpp).
//  Objects carry a fill derived from a token, so overlaps and corruption are detected when they are freed.
#include "harness.h"

#include <NOOB/config.h>
#include <NOOB/memlayout.h>

#include <malloc.h>
#include <pthread.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <deque>
#include <functional>
#include <mutex>
#include <random>
#include <set>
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

// the arena of block `ptr`
static uintptr_t arena_of(void* ptr) {
    uintptr_t addr = (uintptr_t) mem(ptr);
    return addr & ~(single_arena_size(extract_power(addr)) - 1);
}

// a mutex-protected queue of objects, to pass them between threads
struct Queue {
    std::mutex lock;
    std::deque<Obj> objs;

    void push(const Obj& o) {
        std::lock_guard guard{lock};
        objs.push_back(o);
    }

    size_t size() {
        std::lock_guard guard{lock};
        return objs.size();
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
    std::atomic<int> allocated{0};
    run_threads(4, [&](int) {
        void* ptr = malloc(64);
        {
            std::lock_guard guard{lock};
            uintptr_t addr = (uintptr_t) mem(ptr);
            arenas.push_back(addr >> (extract_power(addr) + TAG_WIDTH));
        }
        // (all threads stay alive until all allocated: an exited thread's allocator, and arenas, go to the next thread)
        allocated++;
        while (allocated < 4)
            ;
        free(ptr);
    });
    std::sort(arenas.begin(), arenas.end());
    CHECK(std::adjacent_find(arenas.begin(), arenas.end()) == arenas.end());
}

// a thread that exited hands its allocator, with its arenas, to the next thread
TEST(exited_threads_arenas_are_reused) {
    void* first = nullptr;
    void* second = nullptr;
    run_threads(1, [&](int) { first = malloc(64); free(first); });
    run_threads(1, [&](int) { second = malloc(64); free(second); });
    CHECK(first == second);
}

// many short-lived threads, leaving objects behind for other threads to free
TEST(thread_churn) {
    Queue leftovers;
    std::set<uintptr_t> arenas;
    std::mutex lock;
    for (int round = 0; round < 50; round++) {
        run_threads(8, [&](int t) {
            std::mt19937_64 rng(round * 100 + t);
            Obj o;
            // free some of what earlier threads left behind
            for (int i = 0; i < 200 && leftovers.pop(o); i++)
                release(o);
            std::vector<Obj> live;
            for (int i = 0; i < 2000; i++)
                live.push_back(make(rng, 10));
            {
                std::lock_guard guard{lock};
                for (auto& o : live)
                    arenas.insert(arena_of(o.ptr));
            }
            for (size_t i = 0; i < live.size(); i++) {
                if (i % 4 == 0)
                    leftovers.push(live[i]);
                else
                    release(live[i]);
            }
        });
    }
    Obj o;
    while (leftovers.pop(o))
        release(o);
    // 8 threads at a time, each with ~2000 objects (of at most 1 KiB) and some leftovers: if exited threads' arenas
    //  were not reused, 50 rounds would need ~50x as many arenas
    CHECK(arenas.size() < 3000);
}

// a thread that allocates and frees after its allocator was handed on (e.g. in a later thread-specific data destructor)
TEST(allocates_after_thread_exit) {
    static pthread_key_t key; // (created after N00Balloc's own: so its destructor runs after N00Balloc's)
    CHECK(pthread_key_create(&key, [](void*) {
        std::mt19937_64 rng(1);
        std::vector<Obj> live;
        for (int i = 0; i < 200; i++)
            live.push_back(make(rng, 10));
        for (auto& o : live)
            release(o);
    }) == 0);
    // (several at a time: while one thread exits, others start, and take over exited threads' allocators)
    run_threads(4, [&](int) {
        for (int i = 0; i < 100; i++)
            run_threads(1, [&](int) {
                free(malloc(64));
                CHECK(pthread_setspecific(key, (void*) 1) == 0);
            });
    });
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

// a thread that keeps allocating while others free its objects must reuse that memory
TEST(long_lived_producer_reuses_memory) {
    Queue queue;
    std::atomic<bool> done{false};
    std::set<uintptr_t> arenas;
    run_threads(3, [&](int t) {
        std::mt19937_64 rng(t);
        if (t == 0) {
            for (int i = 0; i < 300000; i++) {
                Obj o = make(rng, 8);
                arenas.insert(arena_of(o.ptr));
                queue.push(o);
                // keep at most a few thousand objects alive
                while (queue.size() > 4000)
                    ;
            }
            done = true;
        } else {
            Obj o;
            while (!done || queue.size()) {
                if (queue.pop(o))
                    release(o);
            }
        }
    });
    // ~4000 live objects of at most 256 bytes fit in a few dozen arenas, if freed blocks are reused
    CHECK(arenas.size() < 200);
}

// arenas that fill up, and are then freed by another thread, must be reused
TEST(full_arenas_are_reused) {
    std::atomic<int> filled{0}, freed{0};
    std::vector<Obj> batch;
    std::set<uintptr_t> arenas;
    run_threads(2, [&](int t) {
        std::mt19937_64 rng(t);
        for (int round = 0; round < 100; round++) {
            if (t == 0) {
                // fill a few dozen arenas...
                while (freed < round)
                    ;
                for (int i = 0; i < 3000; i++) {
                    Obj o = make(rng, 6);
                    arenas.insert(arena_of(o.ptr));
                    batch.push_back(o);
                }
                filled = round + 1;
            } else {
                // ...and free all of them
                while (filled <= round)
                    ;
                for (auto& o : batch)
                    release(o);
                batch.clear();
                freed = round + 1;
            }
        }
    });
    // one round needs a few dozen arenas of 16..64 byte blocks: they must be reused in later rounds
    CHECK(arenas.size() < 100);
}

// a full arena that another thread returned (by freeing a block in it), in which its owner then frees a block too
TEST(returned_arena_freed_by_owner) {
    // fill a few arenas: all but the last are full
    std::vector<void*> ptrs;
    for (int i = 0; i < 3 * (1 << TAG_WIDTH); i++)
        ptrs.push_back(malloc(64));
    uintptr_t full = arena_of(ptrs[0]);
    std::vector<void*> in_full;
    for (auto p : ptrs)
        if (arena_of(p) == full)
            in_full.push_back(p);
    // another thread frees one of its blocks (returning it to us), then we free another one
    run_threads(1, [&](int) { free(in_full[0]); });
    free(in_full[1]);
    // both blocks are reused (exactly once), and then new arenas follow
    std::vector<uintptr_t> reused;
    reused.reserve(16); // (allocated up front: it must not take one of those blocks itself)
    for (int i = 0; i < 3 * (1 << TAG_WIDTH); i++) {
        void* p = malloc(64);
        if (arena_of(p) == full)
            reused.push_back((uintptr_t) mem(p));
    }
    std::sort(reused.begin(), reused.end());
    CHECK_EQ(reused.size(), 2u);
    CHECK(reused[0] != reused[1]);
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

// forks while other threads start and exit: the child can still start and exit threads, and allocate
TEST(fork_while_threads_start_and_exit) {
    std::atomic<bool> stop{false};
    run_threads(5, [&](int t) {
        if (t < 4) {
            while (!stop)
                run_threads(1, [](int) { free(malloc(64)); });
            return;
        }
        for (int i = 0; i < 5000; i++) {
            pid_t pid = fork();
            CHECK(pid >= 0);
            if (pid == 0) {
                alarm(10); // (a deadlock fails the test, rather than hang it)
                run_threads(1, [](int) { free(malloc(64)); });
                free(malloc(64));
                _exit(0);
            }
            int status;
            CHECK(waitpid(pid, &status, 0) == pid);
            if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
                fprintf(stderr, "child %d: status 0x%x\n", i, status);
                abort();
            }
        }
        stop = true;
    });
}

int main(int argc, char** argv) {
    return run_tests(argc, argv);
}
