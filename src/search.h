#pragma once
#include "types.h"

extern u64 node_limit; // Nodes the search may use, 0 for no limit

i32 helper_loop(ThreadData *td);
i32 search_loop(ThreadData *td);
void start_search(SearchParameters search);
void search_timed_out(void);
void stopSearch(void);
void wait_for_first_move(void);
void check_node_limit(ThreadData *td);
void exit_search();
u8 try_finalize_search(void);
void print_search_info(void);
void lock_output(void);
void unlock_output(void);
u8 search_in_progress(void);