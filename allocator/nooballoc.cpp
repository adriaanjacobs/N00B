#include "nooballoc.h"
#include "atomic_bitset.h"
#include "atomic_intrusive_stack.h"
#include "locked_intrusive_stack.h"

#include <NOOB/config.h>
#include <NOOB/memlayout.h>

#include <errno.h>
#include <linux/prctl.h>
#include <stddef.h>
#include <assert.h>
#include <sys/mman.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <sys/prctl.h>
#ifdef __x86_64__
#include <asm/prctl.h>  // for arch_prctl definitions
#endif
#include <sys/syscall.h>

#include <pthread.h>

#include <array>
#include <atomic>
#include <new>
#include <queue>
#include <bit>
#include <bitset>
#include <functional>
#include <algorithm>

#define ASSERT_ELSE_PERROR(cond) \
    do {                            \
        bool x = static_cast<bool>(cond);                \
        if (!x) {                       \
            fflush(stdout);                 \
            fflush(stderr);                     \
            fprintf(stderr,"%s:%d: %s: Assertion `%s` failed: ", __FILE__, __LINE__, __func__, #cond); \
            perror("");                                                                         \
            fflush(stderr);                                                                     \
            abort();                                                                            \
        }                                                                                       \
    } while (false)

#define LAM_NONE                0

#define LAM_U57_BITS            6
#define LAM_U57_MASK            (0x3fULL << 57)

#define LAM_U48_BITS            15
#define LAM_U48_MASK            (0x7fffULL << 48)

struct run_on_destruct {
    std::function<void()> func;
    run_on_destruct(auto func) : func{std::move(func)} {}
    ~run_on_destruct() { func(); }
};

#define CONCAT_(x,y) x##y
#define CONCAT(x,y) CONCAT_(x,y)
#define UNIQUE_VAR_NAME CONCAT(_unique_var_, __COUNTER__)
#define defer(block) run_on_destruct UNIQUE_VAR_NAME{[&] () -> void { block; }}

#define NOOB_OBJS_PER_ARENA         (1U << TAG_WIDTH)
#define TAG_T_MAX                   (NOOB_OBJS_PER_ARENA - 1UL)

// implemented in instrumented module
#if COUNT_NOOB_FAILURES
extern "C" uint64_t noob_failed_checks;
extern "C" uint64_t noob_total_dereferences;
#endif

bool noob_is_nonnoob(uintptr_t ptr) {
    return extract_power(ptr) >= NON_NOOB_MIN_POWER;
}

void noob_print_ptr(const char* prefix, void* ptr) {
    fprintf(stderr, "%s: %p\n", prefix, ptr);
    auto ptrint = (uintptr_t) ptr;
    if (noob_is_nonnoob(ptrint)) {
        fprintf(stderr, "\tnon-noob managed pointer\n");
        return;
    }
    
    fprintf(stderr, "\tpower:  %u\n", extract_power(ptrint));
    fprintf(stderr, "\ttoptag: 0x%x\n", extract_toptag(ptrint));
    fprintf(stderr, "\tintag:  0x%x\n", extract_inpointertag(ptrint));
    fprintf(stderr, "\toffset: 0x%lx\n", ptrint & ((1U << extract_power(ptrint)) - 1));
}

inline uintptr_t arena_base(uintptr_t ptr) {
    auto power = extract_power(ptr);
    ptr &= (~0ULL >> (64 - NOOB_TOPTAG_START)); // clear the top bits
    ptr &= ~static_cast<uint64_t>(TAG_T_MAX) << power; // clear the iptag & offset
    return ptr;
}

// We mandate the use of the n00bloader, so that the whole N00B region is reserved up front
// We keep that reservation here, and use mptrotect to carve out arenas. 
//  In each size region, we place the N00B stack first (if any), then the heap arenas
static uintptr_t noob_stack_base(uint8_t power) {
    return size_region_base(power);
}

//  objects that are too large do not have N00B stacks
static bool has_noob_stack(uint8_t power) {
    return block_size(power) < NOOB_STACK_SIZE;
}

static uintptr_t noob_heap_base(uint8_t power) {
    auto base = size_region_base(power);
    if (has_noob_stack(power)) // the heap starts after the stack
        base = noob_stack_base(power) + NOOB_STACK_SIZE;
    return __builtin_align_up(base, single_arena_size(power));
}

// one alloc
struct NOOBBlock {
    void* ptr;
    bool is_definitely_zero;
};

// hands out the memory of the N00B region
//  shared by all threads
class NOOBRegionManager {
    constexpr static size_t num_size_classes = NOOB_MAX_HEAP_POWER - NOOB_MIN_POWER + 1;
    // map size class to next free region
    //  each region starts mapping arenas at noob_heap_base
    std::array<std::atomic<uintptr_t>, num_size_classes> next_arena_base;
    static_assert(std::remove_reference_t<decltype(next_arena_base[0])>::is_always_lock_free);

public:
    NOOBRegionManager() {
        for (uint8_t power = NOOB_MIN_POWER; power <= NOOB_MAX_HEAP_POWER; power++)
            next_arena_base.at(power - NOOB_MIN_POWER) = noob_heap_base(power);
    }

    // makes the next `size` bytes of this size region accessible
    uint8_t* new_arena_for(uint8_t power, size_t size) {
        // relaxed is fine here, nobody waits for this value to change. Just need the RMW to be atomic
        auto base = next_arena_base.at(power - NOOB_MIN_POWER).fetch_add(size, std::memory_order_relaxed);
        assert(base + size <= size_region_base(power) + size_region_size() && "No more VM space available");
        ASSERT_ELSE_PERROR(mprotect((void*) base, size, PROT_READ|PROT_WRITE) == 0);
        return (uint8_t*) base;
    }

    // is `addr` in the arenas we handed out so far?
    bool contains(uint8_t power, uintptr_t addr) const {
        // relaxed is also fine here
        return addr >= noob_heap_base(power) && addr < next_arena_base.at(power - NOOB_MIN_POWER).load(std::memory_order_relaxed);
    }
};

struct NOOBSizeAllocator;

// The NOOBArena metadata lives at the start of the arena area, in the first (reserved) block(s)
//  This "remote" part of it may be used by any thread (e.g. to free a block in another thread's arena)
class alignas(64) 
NOOBRemoteArena {
    // collects blocks freed by non-owning threads, mimalloc-style
    AtomicBitset<NOOB_OBJS_PER_ARENA> remotely_freed;
    // the size allocator that created this arena
    NOOBSizeAllocator* const owner;
    // intrusive linked list `next` field for returned_arenas
    NOOBRemoteArena* next_returned = nullptr;

protected:
    // is this arena on track to be used by the owner, or not?
    // arenas move through a cycle: 
    // 1) FALSE: arenas_with_free_entries (local owner list)
    // 2) TRUE: full -> forgotten
    // 3) FALSE: returned_arenas (or immediately back to local list)
    // 4) FALSE: get_or_create_arena -> back to (1)
    std::atomic<bool> forgotten = false;

public:
    // build type here to use private member
    using ReturnedArenas = AtomicIntrusiveStack<NOOBRemoteArena, &NOOBRemoteArena::next_returned>;

    NOOBRemoteArena(NOOBSizeAllocator* owner) :
        owner{owner}
    {}

    // pin the arena in-place: moving/copying would invalidate the metadata
    NOOBRemoteArena(const NOOBRemoteArena&) = delete;
    NOOBRemoteArena& operator=(const NOOBRemoteArena&) = delete;

    uintptr_t base() const {
        return (uintptr_t) this;
    }

    // extract the power of this arena from the arena base pointer
    //  this helps save space so we can fit the N00BArena metadata into the arena header
    uint8_t power() const {
        return extract_power(base());
    }

    // (at least) the first and last cache line of every arena are never handed out
    //  this is a poor man's way to ensure benign arithmetic-capable boundary objects
    // the first blocks also hold the arena metadata (the N00BArena object)
    //  we only know the size later
    size_t num_reserved_front_blocks() const;

    // at least 64B, or one block if that's larger
    size_t num_reserved_back_blocks() const {
        return std::max(1UL, 64UL / block_size(power()));
    }

    // the index of `ptr`'s block
    uint idx_of_block(void* ptr) const {
        uint idx = extract_inpointertag((uintptr_t) ptr);
        
        // sanity checks
        assert(idx < NOOB_OBJS_PER_ARENA);
        bool is_reserved = idx < num_reserved_front_blocks() || idx >= NOOB_OBJS_PER_ARENA - num_reserved_back_blocks();
        assert(!is_reserved);
        
        return idx;
    }

    bool is_owned_by(const NOOBSizeAllocator* size_allocator) const {
        return owner == size_allocator;
    }

    bool is_remotely_freed(uint idx) const {
        return remotely_freed.test(idx);
    }

    // for threads other than the owner
    //  mark as free in the `remotely_freed` bits, 
    //  and return the arena to its owner if it had forgotten about it
    void free_remotely(void* ptr) {
        uint block_idx = idx_of_block(ptr);
        bool was_freed = remotely_freed.test_and_set(block_idx);
        assert(!was_freed && "Double free! This block is already free.");
        // final double free check happens later, once the owner reads the remote free bits
        return_to_owner_if_forgotten();
    }

protected:
    bool has_remote_frees() const {
        return remotely_freed.any();
    }

    // reset the remotely_freed bits 
    //  and calls `fn(idx)` for each freed object
    template<typename Fn>
    void take_remote_frees(Fn&& fn) {
        remotely_freed.reset_all(fn);
    }

    // mark this arena as unforgotten
    //  and return whether we were the one to unforget it
    bool i_unforget_it() {
        bool was_forgotten = forgotten.exchange(false);
        return was_forgotten;
    }

private:
    // if the owner had forgotten about this arena, push it onto the owner's returned_arenas
    //  (only for remote frees: the owner takes its forgotten arenas back itself, with i_unforget_it)
    void return_to_owner_if_forgotten();
};


// The complete arena metadata, including the members that only the owning thread may manipulate
//  all functions on this object are _only_ called by owning threads :)
struct NOOBArena : protected NOOBRemoteArena {
    // on its own cache line: other threads write to the shared part, the owner writes to this part
    alignas(64) 
    std::bitset<NOOB_OBJS_PER_ARENA> free_status;
    // fresh blocks have never been allocated before
    //  they are, by definition, free
    std::bitset<NOOB_OBJS_PER_ARENA> fresh_status;

    // only checks the private bits:
    //  may over-estimate fullness (some remote frees not seen)
    //  but cannot under-estimate fullness
    // for maximum accuracy, merge remote free bits before calling this
    bool is_full() const {
        return free_status.none();
    }

    // constructed in place, at the start of its arena
    NOOBArena(void* intended_base, uint8_t intended_power, NOOBSizeAllocator* owner) : // intended_X args are for sanity check
        NOOBRemoteArena{owner}
    {
        assert(base() == (uintptr_t) intended_base && "NOOBArena constructed at the wrong address");
        // everything we know (e.g. our power) is derived from our address
        assert(power() == intended_power && "NOOBArena constructed in the wrong size region");
        assert(base() % single_arena_size(power()) == 0 && "NOOBArena must be aligned to its arena size");

        free_status.flip(); // set all to free
        fresh_status.flip(); // at first, all blocks are fresh

        // set the reserved blocks to "allocated" at the front and back
        for (uint i = 0; i < num_reserved_front_blocks(); i++) {
            free_status[i] = false;
            fresh_status[i] = false;
        }
        for (uint i = 0; i < num_reserved_back_blocks(); i++) {
            auto reserved_obj_idx = free_status.size() - 1 - i;
            free_status[reserved_obj_idx] = false;
            fresh_status[reserved_obj_idx] = false;
        }
        assert(free_status.any()); // otherwise this arena is so small we just filled it with arithmetic padding
    }

    // mark this full arena as forgotten: it is in none of our lists anymore
    //  the first free into it (local/remote) will return it to us
    //  returns whether we forgot it (otherwise, it has free entries again & we keep it)
    bool forget_if_no_remote_frees() {
        assert(!forgotten); // no races on this, we are owner
        forgotten = true;

        // catch a race here where a remote free came in _after_ we decided to forget this arena
        //  if so, take it back right away (unless a remote free already returned it)
        //  this is necessary: without it, a remote thread may free _before_ we were marked as forgotten
        //      and then no one would unforget us
        if (has_remote_frees())
            // return_to_owner-style race to see who unforgets it
            if (i_unforget_it()) {
                // if it's us, let the caller put it back into arenas_with_free_entries
                collect_remote_frees();
                return false;
            }
        return true;
    }

    using NOOBRemoteArena::i_unforget_it;

    NOOBBlock allocate_at(uint idx) {
        // use this one
        free_status[idx] = false;
        bool was_fresh = fresh_status[idx];
        fresh_status[idx] = false;

        // calculate the address of the block at this idx
        auto ptr = base() + idx * block_size(power());
        assert(extract_power(ptr) == power());

#if NOOB_TAG_POINTERS
        // embed the lowestMSBs in the top bits now
        auto iptag = extract_inpointertag(ptr);
        assert(iptag <= TAG_T_MAX);
        auto topmask = static_cast<uint64_t>(iptag) << NOOB_TOPTAG_START;
        ptr |= topmask;
#endif
        return {(void*) ptr, was_fresh};
    }

    NOOBBlock allocate() {
        auto idx = free_status._Find_first();
        assert(idx < free_status.size());
        return allocate_at(idx);
    }

    // the index of the allocated block `ptr` points to
    uint idx_of_allocated_block(void* ptr) const {
        auto idx = idx_of_block(ptr);
        assert(free_status[idx] == false && !is_remotely_freed(idx) && "Double free! This block is already free.");
        return idx;
    }

    void free(void* ptr) {
        free_status[idx_of_allocated_block(ptr)] = true;
    }

    // merges remote frees into our local free bits
    void collect_remote_frees() {
        take_remote_frees([&](size_t idx) {
            assert(free_status[idx] == false && "Double free! This block is already free.");
            free_status[idx] = true;
        });
    }
};
static_assert(sizeof(NOOBArena) == 2*64); // max two cache lines! (one local, one remote)

inline size_t NOOBRemoteArena::num_reserved_front_blocks() const {
    return __builtin_align_up(sizeof(NOOBArena), block_size(power())) / block_size(power());
}

struct NOOBSizeAllocator {
    // if there are any free arenas, they will be in the front here
    //  FIFO arena reuse (instead of stack/LIFO like before) because otherwise we can hit 
    //  an adverse case on alternating malloc/free where an arena is constantly getting put into the list/taken out of the list
    //      there might be a "recency" downside to this implementation, but it's hard to predict/optimize for
    std::queue<NOOBArena*> arenas_with_free_entries;
    // forgotten (full) arenas that (remote) threads freed objects in
    NOOBRemoteArena::ReturnedArenas returned_arenas;
    const uint8_t power;
    // shared among all size allocators in all threads
    NOOBRegionManager& region_man;

    NOOBSizeAllocator(uint8_t power, NOOBRegionManager& region_man) : 
        power{power},
        region_man{region_man}
    {}

    NOOBArena* get_or_create_arena() {
        if (!arenas_with_free_entries.empty()) {
            assert(!arenas_with_free_entries.front()->is_full() && "arenas_with_free_entries should only hold arenas with free entries");
            return arenas_with_free_entries.front();
        }

        // no free arenas in our local list, check the returned arenas
        returned_arenas.take_all([&](NOOBRemoteArena* remote) {
            auto arena = one_of_us(remote);
            assert(arena && "only our own arenas should be returned to us");
            // in rare cases, a returned arena may still be full:
            //  if (i) a remote thread stalls after deciding to return the arena, and
            //      (ii) the owner locally frees a block, unforgets it, fills it up again, and forgets it again
            //  then the remote thread will observe a forgotten (but non-free) arena, and return it. 
            //      That's no biggie: we check for it here
            arena->collect_remote_frees();
            if (arena->is_full())
                if(arena->forget_if_no_remote_frees())
                    return; // we've forgotten it or it's in the returned list
            // if wasn't full or we haven't forgotten it
            arenas_with_free_entries.push(arena);
        });
        if (!arenas_with_free_entries.empty())
            return arenas_with_free_entries.front();

        // there are no free entries in any of the arenas, create a new one
        //  sometimes, we have to create more than one arena here to fill the minimum amount of memory we get from the OS
        auto new_arenas_to_create = 1;
        auto multiarena_size = single_arena_size(power);
        bool do_multiarena = single_arena_size(power) < 0x1000;
        if (do_multiarena) {
            assert(0x1000 % single_arena_size(power) == 0);
            new_arenas_to_create = 0x1000/single_arena_size(power);
            multiarena_size = 0x1000;
        }
        auto multiarena_base = region_man.new_arena_for(power, multiarena_size);

        // iterate through the arena space. for non-multiarenas, this loop executes just once
        do {
            new_arenas_to_create--;
            void* base = multiarena_base + new_arenas_to_create * single_arena_size(power);
            // in-place construct the arena!
            arenas_with_free_entries.push(new (base) NOOBArena{base, power, this});

        } while (new_arenas_to_create);
        
        return arenas_with_free_entries.front();
    }

    NOOBBlock allocate() {
        auto arena = get_or_create_arena();
        auto ret = arena->allocate();
        assert(ret.ptr);

        // if we just filled this arena (also counting other threads' frees), 
        //  then forget about it
        if (arena->is_full())
            arena->collect_remote_frees();
        if (arena->is_full())
            if (arena->forget_if_no_remote_frees()) {
                // we have successfully forgotten it
                assert(arena == arenas_with_free_entries.front());
                arenas_with_free_entries.pop();
            } // else we keep it in the local list
        return ret;
    }

    // find the arena in which `ptr` points (may be remote)
    NOOBRemoteArena* align_to_arena(void* ptr) {
        uintptr_t base = arena_base((uintptr_t) ptr);
        assert(region_man.contains(power, base) && "Cannot find block to free in any arena??");
        return (NOOBRemoteArena*) base;
    }

    // aborts if `ptr`'s block is not currently allocated
    void assert_is_allocated(void* ptr) {
        auto remote = align_to_arena(ptr);
        if (auto arena = one_of_us(remote))
            arena->idx_of_allocated_block(ptr);
        else // another thread's arena: only check its remote free bits
            assert(!remote->is_remotely_freed(remote->idx_of_block(ptr)) && "Double free! This block is already free.");
    }

    void free(void* ptr) {
        auto remote = align_to_arena(ptr);
        auto arena = one_of_us(remote);
        if (!arena)
            return remote->free_remotely(ptr);
        bool was_full = arena->is_full();
        arena->free(ptr);
        // if the arena was full (i.e. forgotten), check if we are the first to observe this
        //  and if are (we win the race), add it to our local list of free arenas right away
        if (was_full)
            // (this is like return_to_owner() 
            //  but with a fast-path to our local list, 
            //  since we are owner)
            if (arena->i_unforget_it())
                arenas_with_free_entries.push(arena);
    }

    // zalloc and malloc take the same block now
    void* zalloc() {
        auto block = allocate();
        if (!block.is_definitely_zero) {
            memset(noob_striptop(block.ptr), 0, block_size(power));
            block.is_definitely_zero = true;
        }
        
        return block.ptr;
    }

private:
    // the only safe conversion from a remote arena to a local one
    NOOBArena* one_of_us(NOOBRemoteArena* arena) {
        if (arena->is_owned_by(this))
            return (NOOBArena*) arena; // we are the owner
        return nullptr;
    }
};

// mark the arena as not forgotten, 
//  and if we are the first to do so, place it into the returned_arenas
inline void NOOBRemoteArena::return_to_owner_if_forgotten() {
    if (i_unforget_it())
        owner->returned_arenas.push(this);
}

static void verify_noob_memlayout() {
    // Verify memory layout:
    // The first mapping MUST be the large PROT_NONE reservation ending at NOOB_MAX_ADDR.
    FILE* f = fopen("/proc/self/maps", "r");
    if (!f) {
        perror("fopen /proc/self/maps");
        abort();
    }
    
    unsigned long start, end;
    char perms[5];
    char line[1024];
    
    if (!fgets(line, sizeof(line), f)) {
        fprintf(stderr, "Startup check failed: /proc/self/maps is empty\n");
        abort();
    }
    fclose(f);

    int ret = sscanf(line, "%lx-%lx %4s", &start, &end, perms);
    if (ret != 3) {
        fprintf(stderr, "Startup check failed: Could not parse first line of maps: %s", line);
        abort();
    }

    bool is_reservation = (end == NOOB_MAX_ADDR) && (strcmp(perms, "---p") == 0);

    if (!is_reservation) {
        fprintf(stderr, "Startup check failed: Expected first mapping to be PROT_NONE ending at 0x%lx.\n", NOOB_MAX_ADDR);
        fprintf(stderr, "Found instead: %s", line);
        abort();
    }

    fprintf(stderr, "Verified N00B reservation [0x%lx-0x%lx]\n", start, end);            
}

// if we are linking into a hardened program, this function will be defined by the NOOB compiler
extern "C" void noob_initialize_noobstacks() __attribute__((weak));

// one allocator per thread
struct NOOBThreadAllocator {
    static constexpr uint8_t min_power = std::max(4, NOOB_MIN_POWER);
    static constexpr uint8_t max_power = NOOB_MAX_HEAP_POWER;
    static_assert(max_power > min_power && max_power < NON_NOOB_MIN_POWER && max_power <= (42 - TAG_WIDTH));
    static constexpr size_t num_powers = max_power - min_power + 1;

    // allocator per size class, at index `power - min_power`
    //  sizeallocators should never move in memory, since arenas refer back to them
    std::array<NOOBSizeAllocator, num_powers> per_size_allocators;
    // intrusive linked list member for exited_allocators
    NOOBThreadAllocator* next_exited = nullptr;

    NOOBThreadAllocator(NOOBRegionManager& region_man) :
        // use a helper here to construct size allocators for each valid power
        per_size_allocators{make_size_allocators(region_man, std::make_index_sequence<num_powers>{})}
    {}

    // builds the array in place: {NOOBSizeAllocator{min_power + 0, ...}, NOOBSizeAllocator{min_power + 1, ...}, ...}
    //  as size allocators cannot be copied or moved
    template<size_t... index>
    static std::array<NOOBSizeAllocator, num_powers> make_size_allocators(NOOBRegionManager& region_man, std::index_sequence<index...>) {
        return {NOOBSizeAllocator{min_power + index, region_man}...};
    }

    NOOBSizeAllocator& getSizeAllocatorForPower(uint8_t power) {
        size_t index = power - min_power;
        return per_size_allocators.at(index);
    }

    NOOBSizeAllocator& getSizeAllocatorFor(size_t allocation_size) {
        if (allocation_size < 16)
            allocation_size = 16;
        return getSizeAllocatorForPower(std::countr_zero(std::bit_ceil(allocation_size)));
    }

    void* allocate(size_t nbytes) {
        return getSizeAllocatorFor(nbytes).allocate().ptr;
    }

    // aborts unless `ptr` points to the start of a block with a valid toptag
    void assert_ptr_valid(void* ptr) {
#if NOOB_TAG_POINTERS
        // now for a quick security check
        // check that it is still pointing to the original alloc
        bool freed_pointer_in_bounds = extract_inpointertag((uintptr_t) ptr) == extract_toptag((uintptr_t) ptr);
#if COUNT_NOOB_FAILURES
        noob_total_dereferences++;
        noob_failed_checks += !freed_pointer_in_bounds;
#else
        assert(freed_pointer_in_bounds);
#endif
#endif
        // check that it is pointing to the base of the alloc
        assert(extract_offset((uintptr_t) ptr) == 0);
    }

    void free(void* ptr) {
        assert_ptr_valid(ptr);
        // now delegate to the relevant size allocator to mark as free
        getSizeAllocatorForPower(extract_power((uintptr_t) ptr)).free(ptr);
    }

    void* realloc(void* oldptr, size_t newsize) {
        assert_ptr_valid(oldptr);
        auto power = extract_power((uintptr_t) oldptr);
        getSizeAllocatorForPower(power).assert_is_allocated(oldptr);
        auto oldsize = 1ULL << power;
        if (oldsize >= newsize)
            return oldptr;
        auto newptr = allocate(newsize);
        memcpy(noob_striptop(newptr), noob_striptop(oldptr), oldsize);
        free(oldptr);
        return newptr;
    }

    void* zalloc(size_t nbytes) {
        return getSizeAllocatorFor(nbytes).zalloc();
    }
};

// process-level N00B allocator: manages per-thread allocators
struct NOOBAllocator {
    NOOBRegionManager regions;

    // allocators whose thread has exited
    LockedIntrusiveStack<NOOBThreadAllocator, &NOOBThreadAllocator::next_exited> exited_allocators;
    // when a thread exits, pthread passes the value associated with this key to on_thread_exit
    //  in our case, that will be the threadallocator
    pthread_key_t thread_exit_key;

    // this thread's allocator
    static inline thread_local NOOBThreadAllocator* curthread_allocator NOOB_FAST_TLS = nullptr;

    NOOBAllocator() {
        fprintf(stderr, "Initializing NOOB...\n");
        
        verify_noob_memlayout();

        if (noob_initialize_noobstacks) // the function exists. we are linked into a hardened NOOB program
            noob_initialize_noobstacks();

#if NOOB_TAG_POINTERS
#if __aarch64__
        // start by enabling the tagged address ABI
        if (prctl(PR_SET_TAGGED_ADDR_CTRL, PR_TAGGED_ADDR_ENABLE, 0, 0, 0, 0) == -1) {
            perror("enable tagged address kernel abi");
            assert(!"AArch64 platform does not support TBI!");
        }
#elif __x86_64__
        { // assuming a LAM platform here. UAI is not supported by the kernel yet. 
            uint64_t max_tag_bits;
            if (syscall(SYS_arch_prctl, ARCH_GET_MAX_TAG_BITS, &max_tag_bits)) {
                perror("ARCH_GET_MAX_TAG_BITS");
                assert(!"Kernel does not support LAM!\n");
            }

            assert(max_tag_bits == LAM_U48_BITS && "Please enable LAM U48 support on this kernel.");

            if (syscall(SYS_arch_prctl, ARCH_ENABLE_TAGGED_ADDR, LAM_U48_BITS)) {
                perror("ARCH_ENABLE_TAGGED_ADDR");
                assert(!"Kernel does not support LAM!\n");
            }

            uint64_t untag_mask = 0;
            if (syscall(SYS_arch_prctl, ARCH_GET_UNTAG_MASK, &untag_mask)) {
                perror("ARCH_GET_UNTAG_MASK");
                assert(!"Weird: kernel supports enough bits but mask is different than expected");
            }
            assert(untag_mask == ~LAM_U48_MASK && "Kernel LAM U48 mask is different than expected?");
        }
#else
#error Unsupported platform
#endif
#endif

        // The non-NOOB memory region is mapped at address 2^NON_NOOB_MIN_POWER -> VA_MAX. Instrumentation ignores these pointers as follows:
        //  the dereferences checks:
        //      on x86 UAI: will explicitly ignore pointers with that power
        //      on AArch64: will implicitly ignore those pointers because the NON_NOOB_MIN_POWER is 48, which means that the "in-pointer tag" will be read as 0 from the upper bits, and the toptag too.
        //  the arithmetic check will "transparently" do so, based on the assumption that non-noob memory object are supposedly "huge" (i.e. 2^NON_NOOB_MIN_POWER bytes), and allocated in arenas that are 2^TAG_WIDTH * 2^NON_NOOB_MIN_POWER bytes large
        //      the idea is that arithmetic on those is unlikely to escape the arena boundaries. Arena boundaries exist at multiples of 2^TAG_WIDTH * 2^NON_NOOB_MIN_POWER
        //          on AArch64 systems, this is 2^8 * 2^48 = 2^56 bytes, which is larger than the entire virtual address space (2^48) -> no real arithmetic restrictions. 
        //          on UAI x86 systems, this is 2^7 * 2^35 = 2^42 bytes, which is the size of a size region -> we will effectively restrict arithmetic to within the size region boundaries. 
        //              to ensure that this does not cause issues for non-noob-managed memory that is allocated near these boundaries, we map a page at the start and end of the non-noob-managed memory region
        {
            auto compat_guard_start = mmap((void*)size_region_base(NON_NOOB_MIN_POWER), 0x1000, PROT_NONE, MAP_FIXED_NOREPLACE|MAP_ANON|MAP_PRIVATE|MAP_NORESERVE, -1, 0);
            if (compat_guard_start == MAP_FAILED)
                ASSERT_ELSE_PERROR(errno == EEXIST);
            auto compat_guard_end = mmap((void*)(size_region_base(NON_NOOB_MIN_POWER) + size_region_size() - 0x2000), 0x1000, PROT_NONE, MAP_FIXED_NOREPLACE|MAP_ANON|MAP_PRIVATE|MAP_NORESERVE, -1, 0);
            if (compat_guard_end == MAP_FAILED)
                ASSERT_ELSE_PERROR(errno == EEXIST);
        }

        ASSERT_ELSE_PERROR(pthread_key_create(&thread_exit_key, on_thread_exit) == 0);
        ASSERT_ELSE_PERROR(pthread_atfork(before_fork, after_fork, after_fork) == 0);

        hooked = true;
    }

    // this thread's NOOBThreadAllocator
    NOOBThreadAllocator& curthread() {
        if (!curthread_allocator)
            curthread_allocator = adopt_or_create();
        return *curthread_allocator;
    }

private:
    // an exited thread's allocator, or else a new one
    NOOBThreadAllocator* adopt_or_create() {
        NOOBThreadAllocator* allocator = exited_allocators.pop();
        if (!allocator)
            allocator = new NOOBThreadAllocator{regions}; // (we're inside N00Balloc: this comes from glibc)
        // make sure this allocator gets passed to the on_thread_exit function
        int err = pthread_setspecific(thread_exit_key, allocator);
        assert(err == 0);
        return allocator;
    }

    static void on_thread_exit(void* allocator);
    static void before_fork();
    static void after_fork();
};

// never destroyed
NOOBAllocator& noob_allocator = *new NOOBAllocator{};

// thread exit callback
//  record its allocator in the list
void NOOBAllocator::on_thread_exit(void* allocator) {
    assert(curthread_allocator == allocator);
    curthread_allocator = nullptr;
    noob_allocator.exited_allocators.push((NOOBThreadAllocator*) allocator);
    // FIXME: if allocations happen _after_ this point on this thread, we'll recreate
    //   a new allocator and register this destructor again
    //  that will happen a few times (4, under glibc it seems) until pthread stops honoring
    //  our registered destructor, at which point the allocator will leak
}

// make sure we have all the locks before fork here, so
//  the process doesn't randomly resume/start with a locked mutex somewhere
//  because we killed a bunch of threads
void NOOBAllocator::before_fork() {
    noob_allocator.exited_allocators.lock();
}

// unlock in both parent and child
void NOOBAllocator::after_fork() {
    noob_allocator.exited_allocators.unlock();
}

void* noob_malloc(size_t nbytes) {
    assert(noob_inside);
    return noob_allocator.curthread().allocate(nbytes);
}

void noob_free(void* ptr) {
    assert(noob_inside);
    if (!ptr)
        return;
    noob_allocator.curthread().free(ptr);
}

void* noob_realloc(void* oldptr, size_t newsize) {
    assert(noob_inside);
    if (!oldptr)
        return noob_allocator.curthread().allocate(newsize);
    if (!newsize) {
        noob_allocator.curthread().free(oldptr);
        return NULL;
    }
    return noob_allocator.curthread().realloc(oldptr, newsize);
}

void* noob_memalign(size_t alignment, size_t size) {
    assert(noob_inside);
    assert(std::popcount(alignment) == 1); // pow2. might fail if 0
    size = std::max(alignment, std::bit_ceil(size));
    return noob_allocator.curthread().allocate(size);
}

void* noob_calloc(size_t nbytes) {
    assert(noob_inside);
    return noob_allocator.curthread().zalloc(nbytes);
}

size_t noob_usable_size(void* ptr) {
    assert(noob_inside);
    auto power = extract_power((uintptr_t) ptr);
    return 1ULL << power;
}

static uintptr_t noob_embed_inpointer_tag(uintptr_t ptr, uint16_t tag) {
    auto power = extract_power(ptr);
    auto offset = ptr & ((1ULL << power) - 1);

    ptr >>= power;
    ptr &= ~static_cast<uint64_t>(TAG_T_MAX);
    assert(tag <= NOOB_OBJS_PER_ARENA - 1);
    ptr |= tag;
    ptr <<= power;
    ptr |= offset;

    return ptr;
}

#if TRACK_ARITH_STATS
static uint64_t cnt_in_bounds_arithmetic = 0;
static std::map<void*, std::map<int64_t, uint64_t>> cnt_out_of_bounds_arithmetic;

void record_oob_status(intptr_t obj_addr, size_t obj_size, void* ptr, void* invoking_addr) {
    auto offset = (intptr_t) ptr - obj_addr;
    if (offset >= 0 && (uint64_t) offset < obj_size) {
        cnt_in_bounds_arithmetic++;
    } else { // oob
        assert(offset != 0);
        if (offset < 0)
            cnt_out_of_bounds_arithmetic[invoking_addr][offset]++;
        else
            cnt_out_of_bounds_arithmetic[invoking_addr][offset - (obj_size - 1)]++;
    }
}
#endif

[[gnu::destructor]]
void print_stats() {
#if TRACK_ARITH_STATS
    fprintf(stderr, "OOB stats: <addr> <oob offset> <occurence>\n");
    fprintf(stderr, "0\t\t%lu\n", cnt_in_bounds_arithmetic);
    for (auto& [addr, stats] : cnt_out_of_bounds_arithmetic) {
        for (auto& [offset, cnt] : stats) {
            fprintf(stderr, "%p\t\t%ld\t\t%lu\n", addr, offset, cnt);
        }
    }
#endif

#if COUNT_NOOB_FAILURES
    fprintf(stderr, "noob_total_dereferences = %ld\n", noob_total_dereferences);
    fprintf(stderr, "noob_failed_checks = %ld (%.2f%%)\n", noob_failed_checks, 100.0f*noob_failed_checks/noob_total_dereferences);
#endif
}


static void check_ptr_arithmetic(void* ptr, void* base) {
    auto baseint = (uintptr_t) base;
    auto ptrint = (uintptr_t) ptr;

    auto power = extract_power(baseint);
    auto mask_invariant_bits = (~static_cast<uint64_t>(TAG_T_MAX)) << power;
    auto arith_area_size = ~mask_invariant_bits;
    auto aritharea_base = baseint & mask_invariant_bits;
    auto offset = ptrint - aritharea_base;
    if (offset >= arith_area_size) {
        fprintf(stderr, "\n\nOut of bounds arithmetic detected!!\n");
        noob_print_ptr("ptr", ptr);
        noob_print_ptr("base", base);
        fprintf(stderr, "aritharea of base is [%p, %p[ (size: %lu)\n", (void*) aritharea_base, (void*) (aritharea_base + arith_area_size), arith_area_size);
        fprintf(stderr, "offset of ptr in aritharea is %ld\n", static_cast<intptr_t>(offset));
    }
    assert(offset < arith_area_size);
}

extern "C" {

void noob_allocate_stacks(void** stack_array, uint8_t lowest_power, uint8_t highest_power) {
    fprintf(stderr, "Allocating NOOB stacks between %d and %d...\n", lowest_power, highest_power);
    assert(highest_power >= lowest_power);
    assert(lowest_power >= std::max(3, NOOB_MIN_POWER) && "We don't map noobstacks for stack objects too small");
    assert(has_noob_stack(highest_power) && "We don't map noobstacks for objects > NOOB_STACK_SIZE");
    assert(highest_power < NON_NOOB_MIN_POWER);
    for (uint power = lowest_power; power <= highest_power; power++) {
        auto stack = (void*) noob_stack_base(power);
        assert(noob_stack_base(power) + NOOB_STACK_SIZE <= noob_heap_base(power) && "noob stack should not overleap the heap");
        assert(extract_power((uintptr_t) stack) == power);
        assert(extract_toptag((uintptr_t) stack) == 0); // stackptr shouldnt be toptagged
        // we leave a guard page at the end here to detect stack overflow
        ASSERT_ELSE_PERROR(mprotect(stack, NOOB_STACK_SIZE - 0x1000, PROT_READ|PROT_WRITE) == 0);
        stack_array[power] = stack;
    }
}

void noob_access_check(void* ptr, void* base, bool checkDeref, bool checkArith) {
    // fprintf(stderr, "noob_access_check(%p, %p)\n", ptr, base);
    if (checkArith)
        check_ptr_arithmetic(ptr, base);
    
    auto power = extract_power((uintptr_t) base);
    auto embedded_tag = extract_inpointertag((uintptr_t) ptr);
    auto top_tag = extract_toptag((uintptr_t) ptr);

    if (power >= NON_NOOB_MIN_POWER) // ignore uninstrumented pointers
        return;

#if TRACK_ARITH_STATS   // record OOB status for non-dereferenced arithmetic
    intptr_t origobj = noob_embed_inpointer_tag((uintptr_t) base, embedded_tag);
    origobj &= ~((1ULL << power) - 1);  // remove offset -> ptr to start of object
    assert(origobj % (1UL << power) == 0);
    record_oob_status(origobj, 1UL << power, base, __builtin_return_address(0)); // check if the base is coming from OOB
    if (checkArith && !checkDeref) // non-dereferenced escape site, check if the escaping pointer is OOB
        record_oob_status(origobj, 1UL << power, ptr, __builtin_return_address(0));
#endif

    if (!checkDeref) 
        return;
    
    if (embedded_tag != top_tag) {
        fprintf(stderr, "\n\nDereference check failed!!\n");
        noob_print_ptr("ptr", ptr);
        if (base != ptr)
            noob_print_ptr("base", base);

        if (noob_is_nonnoob((uintptr_t) ptr) && noob_is_nonnoob((uintptr_t) base)) 
            asm("int3");

        auto likely_base = noob_embed_inpointer_tag((uintptr_t) ptr, top_tag);
        fprintf(stderr, "likely OOB offset %ld into object at %p (size %lu)\n", ((uintptr_t)ptr) - likely_base, noob_striptop((void*) likely_base), 1UL << power);

        fprintf(stderr, "embedded_tag: %u\n", embedded_tag);
        fprintf(stderr, "top_tag: %u\n", top_tag);
    }
    assert(embedded_tag == top_tag);

    // check if they're accessible
    auto accessptr = (volatile char*) ptr;
    *accessptr;
}

}
