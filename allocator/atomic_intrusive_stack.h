#pragma once

#include <atomic>

// a stack that several threads can simultaneously push onto, and from which one thread can take all objects at once
//  intrusive: each object on the stack must have a `next` member (template parameter) that points to the object below it in the stack
//  exclusive membership: an object must not exist more than once on the stack (to avoid cycles)
// Implements "Treiber's algorithm" for a lock-free stack
template<typename T, T* T::*next>
class AtomicIntrusiveStack {
    std::atomic<T*> top = nullptr;

public:
    void push(T* obj) {
        obj->*next = top.load();
        // threads race to set top to their obj
        //  once successful, other threads fail and retry
        while (!top.compare_exchange_weak(obj->*next, obj))
            ;
    }

    // empties the stack and calls `fn(obj)` on each object
    template<typename Fn>
    void take_all(Fn&& fn) {
        // swap `top` out right away
        //  and then we have a private stack that we can walk in peace
        for (T* obj = top.exchange(nullptr); obj; ) {
            T* below = obj->*next;
            fn(obj);
            obj = below;
        }
    }
};
