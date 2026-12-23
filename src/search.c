#include <stdbool.h>
#include "search.h"
#include "bitboard/bbutils.h"
#include "movement.h"
#include "threads.h"
#include "transposition.h"
#include "globals.h"
#include "tree.h"
#include "evaluator.h"
#include "tables.h"
#include <stdio.h>
#include "pthread.h"
#include "types.h"
#include "util.h"
#include "params.h"
#include "nnue/nnue.h"
#include <unistd.h>

#define FIRST_MOVE_WAIT_MS 50 // Longest a stop waits for the first iteration

#ifdef DEBUG
#include <stdio.h>
#endif

_Atomic volatile u8 is_searching;          // Flag for if search loop is running

// A search must announce its bestmove exactly once, but the soft stop in
// the search loop, the hard timer and the UCI stop command can all race
// to do it. Whoever claims this token first is the one that prints;
// a second bestmove desynchronizes the UCI dialogue with the GUI.
static _Atomic volatile u8 search_finalized = TRUE;

// Held while writing search output, so that no info line can follow or
// split a bestmove. May be taken while holding timer_mutex, not before it.
static pthread_mutex_t output_mutex = PTHREAD_MUTEX_INITIALIZER;

void lock_output(void){
    pthread_mutex_lock(&output_mutex);
}

void unlock_output(void){
    pthread_mutex_unlock(&output_mutex);
}

/*
 * Prints the last completed iteration if that has not happened yet and
 * returns its best move. The caller holds output_mutex.
 */
static Move print_pending_info(void){
    u8 pending = atomic_exchange(&print_pv_info, FALSE); // Cleared first, a newer iteration sets it again
    SearchData data = get_global_pv_data();
    if(data.pv_array){ // get_global_pv_data mallocs, guard failure
        if(pending) printPVInfo(data);
        free(data.pv_array);
    }
    return data.best_move;
}

/*
 * Called from the output thread to report completed iterations
 */
void print_search_info(void){
    if(!print_pv_info || search_finalized) return;
    lock_output();
    if(!search_finalized) print_pending_info();
    unlock_output();
}

/*
 * Ends the current search and prints its bestmove, returns TRUE for
 * exactly one caller per search. The move is printed before returning,
 * so whatever the caller does next cannot change or lose the answer.
 */
u8 try_finalize_search(void){
    lock_output();
    u8 claimed = !atomic_exchange(&search_finalized, TRUE);
    if(claimed){
        stopSearchThreads(); // Before the answer, the GUI may reply with a go at once
        Move move = print_pending_info();
        craig_trace("printing bestmove %d", move);
        if(move != NO_MOVE) printBestMove(move);
        else { // Checkmate or stalemate, there is no move to play
            printf("bestmove (none)\n");
            fflush(stdout);
        }
    }
    unlock_output();
    return claimed;
}

/*
 * Whether a search is running and still owes a bestmove
 */
u8 search_in_progress(void){
    return run_get_best_move && !search_finalized;
}
_Atomic volatile u8 can_shorten;           // Flag for if can leave before timer finishes
_Atomic volatile u8 print_on_depth;        // Flag for whether or not to answer when expected depth is reached

// Search Parameters
_Atomic volatile u32 search_depth;
_Atomic volatile u32 search_time;          // Time budget, 0 to stop after the running iteration
_Atomic volatile u64 start_time;
u64 node_limit;             // Only changes between searches
static u64 completed_nodes; // Nodes of the finished iterations, only used by the main search thread

/*
* Starts the search threads
* Passed the max time and the max depth for the search
* Called from the IO Thread
*/
void start_search(SearchParameters params){
    join_search_threads();
    is_searching   = FALSE; // Set up new search
    print_on_depth = !params.infinite;
    print_pv_info  = FALSE;
    search_finalized = FALSE;

    search_depth = params.depth;
    node_limit   = params.nodes;
    completed_nodes = 0;
    search_time  = params.rec_time;
    start_time   = millis();
    can_shorten  = params.can_shorten;

    craig_trace("start_search rec=%u max=%u depth=%u shorten=%d", params.rec_time, params.max_time, params.depth, params.can_shorten);

    // With the game already over there is nothing to search, answer right away.
    // Even an infinite search does, GUIs would otherwise wait on a finished game
    Move legal[MAX_MOVES];
    Position pos = copy_global_position();
    if(generateLegalMoves(&pos, legal) == 0){
        try_finalize_search();
        return;
    }
    seed_global_best_move(legal[0]);

    tt_new_search();
    run_get_best_move = TRUE;

    // Started before the threads, a search that ends at once must find it to stop it
    if(params.max_time){ // If a time has been set setup the timer (Under a second the timer will not have time to launch)
        #ifdef DEBUG
        printf("info string Starting timer with max time: %d\n", params.max_time);
        #endif
        startTimerThread(params.max_time);
    }
    start_search_threads();
}

/*
 * Called from the timer thread when the search times out, with timer_mutex
 * held so that a stopped timer can never reach a later search
 */
void search_timed_out(void){
    if(best_move_found == FALSE){
        #ifdef DEBUG_PRINT
        printf("info string Max time hit setting searchtime to 0\n");
        #endif
        craig_trace("timer fired: no best move yet, search_time=0");
        search_time = 0;
        can_shorten = TRUE; // A movetime search would otherwise never stop
    }
    else if(run_get_best_move && try_finalize_search()){
        #ifdef DEBUG_PRINT
        printf("info string Max time hit stopping search\n");
        #endif
        craig_trace("timer fired: stopped search");
    }
    else{
        craig_trace("timer fired: nothing to do");
    }
}

/*
 * Ends the search once all threads together used up the node limit
 * Called from the main search thread for every node
 */
void check_node_limit(ThreadData *td){
    u64 nodes = completed_nodes + td->stats.node_count;
    if(td->stats.node_count % NODE_CHECK_INTERVAL == 0) nodes += get_helper_nodes();
    if(nodes < node_limit) return;

    if(best_move_found == FALSE){ // Finish the first iteration, as when the time is up
        search_time = 0;
        can_shorten = TRUE;
    }
    else if(run_get_best_move && try_finalize_search()) stopTimerThread();
}

/*
 * Stops the search without an answer, try_finalize_search gives one
 * Called from the IO Thread
 */
void stopSearch(){
    #ifdef DEBUG_PRINT
    printf("info string Stop search called, stopping search and timer threads\n");
    #endif
    lock_output();
    search_finalized = TRUE;
    stopSearchThreads();
    unlock_output();
    stopTimerThread();
    #ifdef DEBUG_PRINT
    printf("info string Stop search completed, search and timer threads closed\n");
    #endif
}

/*
 * Gives a search that was only just started a moment to finish its first
 * iteration, so that an immediate stop still gets a searched move
 * Called from the IO Thread
 */
void wait_for_first_move(void){
    for(i32 i = 0; i < FIRST_MOVE_WAIT_MS && search_in_progress() && !best_move_found; i++) usleep(1000);
}

/**
 * Call back function from search loop to cancel the thread
 */
void exit_search(){
    is_searching = FALSE;
    quit_thread();
}

/*
 * Returns the time the search should take given its last iterations: the
 * budget times a factor that is worked out from scratch after each of them
 */
static u32 wanted_search_time(ThreadData *td, u32 percent){
    // Read every time, the timer sets it to 0 to stop the search
    u32 budget = (u32)((u64)search_time * percent / 100);
    // If we have found a checkmate then we want to stop searching
    if(td->time_pref == HALT_TIME ||
        td->found_eval[td->depth] >= (CHECKMATE_VALUE-MAX_MOVES)) return 0;

    // In the case of normal time we look at the past moves/evals to see if we need to continue or we can stop
    if(td->time_pref == NORMAL_TIME && td->depth >= TIME_PREF_DEPTHS){
        i32 move_changes = 0;
        i32 min_eval = MAX_EVAL;
        i32 max_eval = MIN_EVAL;
        u32 first = td->depth - TIME_PREF_DEPTHS + 1;
        for(u32 i = first; i <= td->depth; i++){
            max_eval = MAX(max_eval, td->found_eval[i]);
            min_eval = MIN(min_eval, td->found_eval[i]);
            if(i > first && td->found_move[i] != td->found_move[i-1]) move_changes++;
        }
        i32 centipawn = nnue_active ? 1 : PawnValue / 100; // The evaluations differ in scale
        i32 range = (max_eval - min_eval) / centipawn;
        if(move_changes > 3 || range >= UNSTABLE_EVAL_RANGE)      td->time_pref = EXTEND_TIME;
        else if(move_changes == 0 && range <= STABLE_EVAL_RANGE)  td->time_pref = REDUCE_TIME;
    }

    if(td->time_pref == REDUCE_TIME) return (u32)((real64)budget * SEARCH_REDUCTION_LEVEL);
    if(td->time_pref == EXTEND_TIME) return (u32)((real64)budget * SEARCH_EXTENSION_LEVEL);
    return budget;
}

/*
 * Lazy SMP helper: deepens on its own copy of the position and contributes
 * only through the shared transposition table. It never touches the global
 * PV, the clock or the bestmove, and leaves through exit_search on a stop.
 */
i32 helper_loop(ThreadData *td){
    #ifdef DEBUG_PRINT
    printf("info string entered helper thread, number is %d\n", td->thread_num);
    #endif
    td->depth += td->thread_num % 2; // Spread the helpers over two depths
    while(run_get_best_move && td->depth <= search_depth){
        if(td->depth >= 2) td->avg_eval = (td->found_eval[td->depth-1] + td->found_eval[td->depth-2]) / 2;
        td->found_eval[td->depth] = search_tree(td);
        td->depth++;
    }
    return 0;
}

/*
 * Loop Function for Search Threads
 */
i32 search_loop(ThreadData *td){
    #ifdef DEBUG_PRINT
    printf("info string thread number of search loop is %d\n", td->thread_num);
    #endif
    if(search_depth == 0){
        printf("info string Warning search depth was 0\n");
        return -1;
    }

    // More time for positions where a deeper search often finds something else
    u32 time_percent = 100;
    if(nnue_has_head(NNUE_UNSETTLED)){
        i32 chance = MAX(0, MIN(1000, nnue_head(&td->pos, NNUE_UNSETTLED)));
        time_percent = (u32)(100 + (chance - UNSETTLED_AVERAGE) * UNSETTLED_WEIGHT / 1000);
    }

    // Begin Search
    is_searching = TRUE;

    while(run_get_best_move && td->depth <= search_depth){
        if(td->depth >= 2) td->avg_eval = (td->found_eval[td->depth-1] + td->found_eval[td->depth-2]) / 2;
        u64 helper_start = get_helper_nodes();
        td->time_pref = NORMAL_TIME; // Only counts for one iteration
        td->found_eval[td->depth] = search_tree(td); // Run Search
        completed_nodes += td->stats.node_count;
        td->stats.node_count += get_helper_nodes() - helper_start;
        if(abs(td->found_eval[td->depth]) > CHECKMATE_VALUE && best_move_found){
            // A saturated search bound is not a mate score. Keep the
            // result from the last completed iteration.
            craig_trace("depth %u returned an out-of-range score", td->depth);
            td->depth = search_depth + 1;
            break;
        }
        if(td->pv_array[0] == NO_MOVE){
            // When the opponent has a forced mate every root move clamps
            // to the fail-hard bound and the pv stays empty, which starves
            // best_move_found and makes the search unstoppable. Any legal
            // move serves as the answer in a lost position.
            Move fallback[MAX_MOVES];
            if(generateLegalMoves(&td->pos, fallback) > 0){
                td->pv_array[0] = fallback[0];
                craig_trace("depth %u empty pv, using fallback move", td->depth);
            }
        }
        td->found_move[td->depth] = td->pv_array[0];
        u8 updated = update_global_pv(td->depth, td->pv_array, td->found_eval[td->depth], td->stats, td->search_gen);

        craig_trace("depth %u done eval=%d updated=%d elapsed=%u rec=%u run=%d", td->depth, td->found_eval[td->depth], updated, (u32)(millis() - start_time), (u32)search_time, (i32)run_get_best_move);

        // Gate on best_move_found rather than this depth's update: a search
        // whose updates are rejected must still stop once the budget is
        // half spent instead of running until the hard timer or later
        if(can_shorten && best_move_found && ((u32)(millis() - start_time) >= wanted_search_time(td, time_percent) / 2)
            && try_finalize_search()){ // If over 50% of the time has elapsed we stop the search
            stopTimerThread();
            break;
        }
        td->depth++;
    }

    if(run_get_best_move && td->depth > search_depth && print_on_depth && try_finalize_search()){ // Print best move in the case we reached max depth
        stopTimerThread();
    }
    #ifdef DEBUG_PRINT
    printf("info string Completed search thread, freeing and exiting.\n");
    #endif
    return 0;
}
