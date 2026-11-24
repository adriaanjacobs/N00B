#pragma once

#include <stddef.h>
#include <stdint.h>

#include <atomic>
#include <bit>

// a fixed-size set of bits, which several threads can set at the same time
template<size_t N>
class AtomicBitset {
    static_assert(N % 64 == 0);
    static_assert(std::atomic<uint64_t>::is_always_lock_free);
    std::atomic<uint64_t> words[N / 64] = {};

    static uint64_t mask(size_t idx) {
        return 1ULL << (idx % 64);
    }

public:
    bool test(size_t idx) const {
        return words[idx / 64] & mask(idx);
    }

    bool any() const {
        for (auto& word : words)
            if (word.load())
                return true;
        return false;
    }

    // sets bit `idx`, and returns whether it was set already
    bool test_and_set(size_t idx) {
        return words[idx / 64].fetch_or(mask(idx)) & mask(idx);
    }

    // resets all bits, calling `fn(idx)` for each bit that was set
    //  best effort w.r.t. concurrent test_and_sets()s (may or may be reset here)
    //  but consistent: if we reset them (i.e., we observed them as set), we call fn()
    template<typename Fn>
    void reset_all(Fn&& fn) {
        for (size_t word = 0; word < N / 64; word++) {
            // optimistically skip zero words to avoid an xchg
            //  this is common because we sometimes call `reset_all` in quite quick succession
            if (!words[word].load())
                continue;
            for (auto bits = words[word].exchange(0); bits; bits &= bits - 1)
                fn(word * 64 + std::countr_zero(bits));
        }
    }
};
