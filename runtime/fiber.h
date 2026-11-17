// Minimal cooperative fibers (one per emulated EE thread).
#pragma once
#include <cstddef>

struct Fiber;
Fiber* fiber_current_thread();                 // converts the calling OS thread on first use
Fiber* fiber_create(size_t stack, void (*fn)(void*), void* arg);
void   fiber_switch(Fiber* to);
