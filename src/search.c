#include <stdbool.h>
#include "search.h"
#include "bitboard/bbutils.h"
#include "movement.h"
#include "threads.h"
#include "globals.h"
#include "tree.h"
#include "evaluator.h"
#include "tables.h"
#include <stdio.h>
#include "pthread.h"
#include "types.h"
#include "util.h"
#include "params.h"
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

/*
 * Claims the right to finish the current search, returns TRUE for
 * exactly one caller per search
 */
u8 try_finalize_search(void){
    return !atomic_exchange(&search_finalized, TRUE);
}

/*
 * Whether a search still owes a bestmove. run_get_best_move alone is not
 * enough, it stays set after a fixed depth search has answered.
 */
u8 search_in_progress(void){
    return run_get_best_move && !search_finalized;
}
_Atomic volatile u8 is_helpers_searching;  // Flag for if helper loop is running
_Atomic volatile u8 can_shorten;           // Flag for if can leave before timer finishes
_Atomic volatile u8 print_on_depth;        // Flag for whether or not to print when expected depth is reached

// Search Parameters
_Atomic volatile u8  helpers_run;
_Atomic volatile u32 helpers_search_depth;
_Atomic volatile i32 helper_eval;

_Atomic volatile u32 search_depth;
_Atomic volatile u32 search_time;
_Atomic volatile u64 start_time;


pthread_mutex_t helper_lock = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t helper_cond = PTHREAD_COND_INITIALIZER;
// Incremented on every resume; helpers wait for a generation they have not
// processed yet, so a resume sent while a helper was still searching is
// acted on instead of lost
static u64 helper_resume_gen = 0; // Guarded by helper_lock

/*
* Starts the search threads
* Passed the max time and the max depth for the search
* Called from the IO Thread
*/
void start_search(SearchParameters params){
    join_search_threads();
    is_searching   = FALSE; // Set up new search
    print_on_depth = !params.max_time && params.depth != MAX_DEPTH;
    search_finalized = FALSE;

    search_depth = params.depth;
    search_time  = params.rec_time;
    start_time   = millis();
    can_shorten  = params.can_shorten;

    craig_trace("start_search rec=%u max=%u depth=%u shorten=%d", params.rec_time, params.max_time, params.depth, params.can_shorten);

    // With the game already over there is nothing to search, answer right away
    Move legal[MAX_MOVES];
    Position pos = copy_global_position();
    if(generateLegalMoves(&pos, legal) == 0){
        if(try_finalize_search()) print_best_move = TRUE;
        return;
    }
    seed_global_best_move(legal[0]);

    start_search_threads();

    if(params.max_time){ // If a time has been set setup the timer (Under a second the timer will not have time to launch)
        #ifdef DEBUG
        printf("info string Starting timer with max time: %d\n", params.max_time);
        #endif
        startTimerThread(params.max_time);
    }
}

/*
 * Called from the timer thread when the search times out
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
        craig_trace("timer fired: stopping search");
        stopSearchThreads();
        print_best_move = TRUE;
    }
    else{
        craig_trace("timer fired: nothing to do");
    }
}

/*
 * Stops the search and prints the best move
 * Called from the IO Thread
 */
void stopSearch(){
    #ifdef DEBUG_PRINT
    printf("info string Stop search called, stopping search and timer threads\n");
    #endif
    stopSearchThreads();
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
 * Resumes the helpers at the current depth and eval
 */
static inline void resume_helpers(i32 depth, i32 eval){
    pthread_mutex_lock(&helper_lock);
    helpers_search_depth = depth;
    helper_eval = eval;
    helper_resume_gen++;
    pthread_cond_broadcast(&helper_cond);
    pthread_mutex_unlock(&helper_lock);
}

static inline void stop_helpers(){
    if(!helpers_run) return;
    helpers_run = FALSE;
    resume_helpers(0, MAX_DEPTH+1);
}

// Blocks until a resume newer than last_gen arrives, returns its generation
static inline u64 helper_wait(u64 last_gen){
    pthread_mutex_lock(&helper_lock);
    while (helper_resume_gen == last_gen) pthread_cond_wait(&helper_cond, &helper_lock);
    u64 gen = helper_resume_gen;
    pthread_mutex_unlock(&helper_lock);
    return gen;
}

/*
 * Function to update the search time for the search loop
 */
static void update_search_time(ThreadData *td, u8 updated){
    if(!can_shorten) return;

    // If we are have found a checkmate then we want to stop searching
    if(td->time_pref == HALT_TIME       ||  
        td->found_eval[td->depth] >= (CHECKMATE_VALUE-MAX_MOVES)){
        search_time = 0;
    }

    // If we have a good evaluation and we are in the endgame, extend to look for mate
    if(!updated && td->pos.stage == END_GAME && td->found_eval[td->depth] >= 5){
        td->time_pref = EXTEND_TIME;
    }

    // In the case of normal time we look at the past moves/evals to see if we need to continue or we can stop
    if(td->time_pref == NORMAL_TIME){        
        if(td->depth >= 7){
            Move prev_move = NO_MOVE;
            i32 move_changes = 0;
            i32 min_eval = MAX_EVAL;
            i32 max_eval = 0;
            for(u32 i = td->depth; i >= td->depth - 6; i--){
                if(td->found_eval[i] == 0 && td->found_move[i] == NO_MOVE) continue;
                if(td->found_eval[i] > max_eval) max_eval = td->found_eval[i];
                if(td->found_eval[i] < min_eval) min_eval = td->found_eval[i];
                if(prev_move != td->found_move[i]) move_changes++;
                prev_move = td->found_move[i];
            }  
            if( (move_changes == 0) || (abs(min_eval - max_eval) <= ( 100)))    td->time_pref = REDUCE_TIME;
            if( (move_changes >  3) || (abs(min_eval - max_eval) >= (1000)))    td->time_pref = EXTEND_TIME;
        }
    }

    // Update the search time.
    if(td->time_pref == REDUCE_TIME){
        search_time = (u32)((real64)search_time * SEARCH_REDUCTION_LEVEL);
    }
    if(td->time_pref == EXTEND_TIME){
        search_time = (u32)((real64)search_time * SEARCH_EXTENSION_LEVEL);
    }
}

i32 helper_loop(ThreadData *td){
    #ifdef DEBUG_PRINT
    printf("info string entered helper thread, number is %d\n", td->thread_num);
    #endif
    helpers_run = TRUE;
    pthread_mutex_lock(&helper_lock);
    u64 gen = helper_resume_gen;
    pthread_mutex_unlock(&helper_lock);
    gen = helper_wait(gen);
    while(helpers_run){
        // Recompute every round, the old code latched the first depth and
        // re-searched it forever
        u32 helper_depth = helpers_search_depth + (td->thread_num % 3);
        if(helper_depth > search_depth) break;
        helper_search_tree(td, helper_depth, helper_eval);
        gen = helper_wait(gen);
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

    // Begin Search
    is_searching = TRUE;

    while(run_get_best_move && td->depth <= search_depth){
        if(td->depth >= 2) td->avg_eval = (td->found_eval[td->depth-1] + td->found_eval[td->depth-2]) / 2;
        if(td->depth > MIN_HELPER_DEPTH) resume_helpers(td->depth, td->avg_eval); // Run Search
        td->found_eval[td->depth] = search_tree(td);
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

        update_search_time(td, updated);

        // Gate on best_move_found rather than this depth's update: a search
        // whose updates are rejected must still stop once the budget is
        // half spent instead of running until the hard timer or later
        if(can_shorten && best_move_found && ((u32)(millis() - start_time) >= (search_time) / 2)
            && try_finalize_search()){ // If over 50% of the time has elapsed we stop the search
            stopTimerThread();
            run_get_best_move = FALSE;
            print_best_move = TRUE;
            break;
        }
        td->depth++;
    }
    stop_helpers();

    if(run_get_best_move && td->depth > search_depth && print_on_depth && try_finalize_search()){ // Print best move in the case we reached max depth
        print_on_depth = FALSE;
        print_best_move = TRUE;
    }
    #ifdef DEBUG_PRINT
    printf("info string Completed search thread, freeing and exiting.\n");
    #endif
    return 0;
}
