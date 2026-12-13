#pragma once
#include <3ds.h>

/* The owner must finish before its buffers, socket or handle can be freed. */
static inline void join_worker(Thread *worker) {
    if (!*worker) return;
    while (threadJoin(*worker, U64_MAX) != 0)
        svcSleepThread(10000000LL);
    threadFree(*worker);
    *worker = NULL;
}
