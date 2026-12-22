#pragma once
#include "types.h"
#include "search.h"
#include <stdatomic.h>

#define MAX_THREADS 64 // Upper limit of the Threads option

// Nodes searched by each helper during the current search. Written only by
// the owning thread, padded so that helpers do not share a cache line.
typedef struct {
    _Alignas(128) _Atomic u64 nodes;
} HelperNodes;
extern HelperNodes helper_nodes[MAX_THREADS];

static inline void count_node(ThreadData *td){
    td->stats.node_count++;
    if(td->is_helper_thread){
        _Atomic u64 *nodes = &helper_nodes[td->thread_num].nodes;
        atomic_store_explicit(nodes, atomic_load_explicit(nodes, memory_order_relaxed) + 1, memory_order_relaxed);
    }
    else if(node_limit) check_node_limit(td);
}

i32 startTimerThread(i64 durationInSeconds);
void stopTimerThread();
void set_thread_count(i32 count);
u64 get_helper_nodes(void);
void start_search_threads();
void stopSearchThreads();
void join_search_threads();
void quit_thread();
i32 launch_threads(void);