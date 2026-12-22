#include "transposition.h"
#include "types.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#if defined(__linux__)
    #include <sys/mman.h>
#endif

TTEntry* table = NULL;
u64 key_mask = 0;
static u8 tt_age = 0; // Only changes between searches

/*
 * (Re)allocates the table, rounding down to a power of two. Must not be called
 * while a search is running. On failure the previous table, if any, is kept.
 */
i32 init_tt(i32 size_mb){
    const uint64_t MB = 1ull << 20;
    TTEntry* new_table = NULL;

    // Calculate the table size that is less than or equal to the requested size in MB
    u64 table_size = 1;
    while ((table_size) * sizeof(TTEntry) <= size_mb * MB / 2) table_size = table_size << 1;

    // On linux systems we want to specify the page for better perfomance
#if defined(__linux__) && !defined(__ANDROID__)
    if(size_mb >= 2){
        // aligned_alloc requires the size to be a multiple of the alignment
        u64 alloc_size = (table_size * sizeof(TTEntry) + (2 * MB - 1)) & ~(2 * MB - 1);
        new_table = aligned_alloc(2 * MB, alloc_size);
        if(new_table) madvise(new_table, alloc_size, MADV_HUGEPAGE);
    }
    else new_table = (TTEntry*)calloc(table_size, sizeof(TTEntry));
#else
    new_table = (TTEntry*)calloc(table_size, sizeof(TTEntry));
#endif
    
    if(!new_table){
        printf("info string Failure to allocate Transposition table\n");
        return -1;
    }

    tt_free();
    table = new_table;
    key_mask = table_size - 1;
    tt_clear();

    long long tt_size = table_size * sizeof(TTEntry);
    printf("info string TTEntry Size: %d, Transposition table size: %lld Mb\n", (int)sizeof(TTEntry), tt_size/MB);
    return 0;
}

i32 tt_free(){
    free(table);
    table = NULL;
    return 0;
}

void tt_clear(){
    memset(table, 0, (key_mask+1)*sizeof(TTEntry));
}

void tt_new_search(){
    tt_age += TT_AGE_STEP;
}

TTEntryData get_tt_entry(u64 hash){
    TTEntryData tt_data;
    for(i32 i = 0; i < TT_ROTATION; i++){
        TTEntry* entry = &table[(hash + i) & key_mask];
        tt_data.data = atomic_load_explicit(&entry->data, memory_order_relaxed);
        if(tt_data.data && (tt_data.data ^ atomic_load_explicit(&entry->hash, memory_order_relaxed)) == hash){
            tt_data.fields.node_type &= TT_NODE_TYPE_MASK;
            return tt_data;
        }
    }
    tt_data.data = 0;
    return tt_data;
}

/*
 * A position only ever has one entry, so the slot that already holds it is
 * reused. Otherwise the entry worth the least makes room: an empty one, then
 * one from an earlier search, then the shallowest.
 */
void store_tt_entry(u64 hash, char depth, i32 eval, char node_type, Move move){
    TTEntry* target = NULL;
    i32 target_worth = 0;
    for(i32 i = 0; i < TT_ROTATION; i++){
        TTEntry* entry = &table[(hash + i) & key_mask];
        TTEntryData old;
        old.data = atomic_load_explicit(&entry->data, memory_order_relaxed);
        if(old.data && (old.data ^ atomic_load_explicit(&entry->hash, memory_order_relaxed)) == hash){
            b32 current = (old.fields.node_type & TT_AGE_MASK) == tt_age;
            u8 old_type = old.fields.node_type & TT_NODE_TYPE_MASK;
            // Keep deeper results, and exact ones over bounds of the same depth
            if(current && (depth < old.fields.depth ||
              (depth == old.fields.depth && old_type == PV_NODE && node_type != PV_NODE))) return;
            if(move == NO_MOVE) move = old.fields.move;
            target = entry;
            break;
        }
        i32 worth = old.data == 0 ? -1 : old.fields.depth;
        if(old.data && (old.fields.node_type & TT_AGE_MASK) == tt_age) worth += 256;
        if(target == NULL || worth < target_worth){
            target = entry;
            target_worth = worth;
        }
    }
    TTEntryData tt_data;
    tt_data.fields.eval = eval;
    tt_data.fields.depth = depth;
    tt_data.fields.move = move;
    tt_data.fields.node_type = (u8)node_type | tt_age;
    atomic_store_explicit(&target->data, tt_data.data, memory_order_relaxed);
    atomic_store_explicit(&target->hash, hash ^ tt_data.data, memory_order_relaxed);
}
