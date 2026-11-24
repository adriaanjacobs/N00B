#pragma once

#include <mutex>

// a mutex-guarded stack
//  intrusive: each object on the stack must have a `next` member (template parameter) that points to the object below it in the stack
//      (to avoid memory allocations ^)
//  exclusive membership: an object must not exist more than once on the stack (to avoid cycles)
template<typename T, T* T::*next>
class LockedIntrusiveStack {
    std::mutex lock;
    T* top = nullptr;

public:
    void push(T* obj) {
        std::lock_guard guard{lock};
        obj->*next = top;
        top = obj;
    }

    // returns nullptr if the stack is empty
    T* pop() {
        std::lock_guard guard{lock};
        T* obj = top;
        if (obj)
            top = obj->*next;
        return obj;
    }
};
