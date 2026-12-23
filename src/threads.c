
#include "threads.h"
#include "types.h"
#include "util.h"
#include <stdio.h>
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "globals.h"
#include "search.h"
#include "io.h"

#include <pthread.h>
#include <unistd.h>
#include <errno.h>

// Thread 0 is the main search thread, the rest are helpers
#define SEARCH_STACK_SIZE (8 * 1024 * 1024)
static pthread_t search_threads[MAX_THREADS];
static i32 thread_count = 1;    // Threads option, only used by the IO thread
static i32 threads_started = 0; // Threads of the last search still to be joined
HelperNodes helper_nodes[MAX_THREADS];

// Global variable to control the timer thread
pthread_mutex_t timer_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t timer_cond = PTHREAD_COND_INITIALIZER;
static pthread_t timerThread;

// Bumped on every stop; a timer only fires if its generation still matches,
// so stale timers from earlier searches can never stop a later one and a
// stop that arrives before the timer reaches its wait is not lost
static u64 timer_generation = 0; // Guarded by timer_mutex

typedef struct {
    i64 duration_ms;
    u64 generation;
} TimerArgs;

/*
 * Quits out of a thread
 */
void quit_thread(){
   pthread_exit(NULL);
}

/*
 * Starts a timer that prints out the best move and stops the search on completion
 */
void* timerThreadFunction(void* args_ptr) {
    pthread_detach(pthread_self()); // Never joined, do not leak the handle

    #ifdef DEBUG
    printf("info string Running timer thread function\n");
    fflush(stdout);
    #endif

    TimerArgs args = *(TimerArgs*)args_ptr;
    free(args_ptr);

    //Set up time to wait to
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec  += args.duration_ms / 1000;
    ts.tv_nsec += (args.duration_ms % 1000) * 1000000;
    // Normalize, tv_nsec >= 1e9 makes pthread_cond_timedwait fail with EINVAL
    ts.tv_sec  += ts.tv_nsec / 1000000000;
    ts.tv_nsec  = ts.tv_nsec % 1000000000;

    u8 timed_out; // Whether or not to print after completion

    pthread_mutex_lock(&timer_mutex);
    int result = 0;
    // Wait in a predicate loop: wakeups meant for other timers or spurious
    // wakeups go back to sleep, and a stop that ran before we got here is
    // seen as a generation mismatch rather than lost
    while (timer_generation == args.generation && result != ETIMEDOUT) {
        result = pthread_cond_timedwait(&timer_cond, &timer_mutex, &ts);
    }
    timed_out = (result == ETIMEDOUT) && (timer_generation == args.generation);

    if(timed_out){ // Call the print function after waking up
        #ifdef DEBUG
        printf("info string Timer expired\n");
        fflush(stdout);
        #endif
        search_timed_out();
    }
    pthread_mutex_unlock(&timer_mutex);

    #ifdef DEBUG
    printf("info string timer thread function finished\n");
    fflush(stdout);
    #endif

    return NULL;
}

i32 startTimerThread(i64 duration_ms) {
    TimerArgs *args = malloc(sizeof(TimerArgs));
    #ifdef DEBUG
    printf("info string Starting timer thread\n");
    fflush(stdout);
    #endif

    if(!args){
        printf("info string Warning failed to allocate space for timer args.\n");
        return -1;
    }
    args->duration_ms = duration_ms;
    pthread_mutex_lock(&timer_mutex);
    args->generation = timer_generation;
    pthread_mutex_unlock(&timer_mutex);

    if (pthread_create(&timerThread, NULL, timerThreadFunction, args)) {
        free(args);
        craig_trace("timer pthread_create FAILED");
        perror("info string Failed to create timer thread\n");
        return 1;
    }
    craig_trace("timer started for %lld ms", (long long)duration_ms);
    #ifdef DEBUG
    printf("info string Timer thread started\n");
    fflush(stdout);
    #endif
    return 0;
}

/*
 * Cancels any outstanding timer threads
 */
void stopTimerThread() {
    #ifdef DEBUG_PRINT
    printf("info string Stopping timer thread\n");
    fflush(stdout);
    #endif

    pthread_mutex_lock(&timer_mutex);
    timer_generation++;
    pthread_cond_broadcast(&timer_cond);
    pthread_mutex_unlock(&timer_mutex);

    #ifdef DEBUG_PRINT
    printf("info string Timer thread stopped\n");
    fflush(stdout);
    #endif
}


void *input_thread_entry(void *arg) {
    (void)arg;

    #ifdef DEBUG_PRINT
    printf("info string Input Thread running...\n");
    #endif

    inputLoop();
    return NULL;
}

void *output_thread_entry(void *arg) {
    (void)arg;

    #ifdef DEBUG_PRINT
    printf("info string Output Thread running...\n");
    #endif

    outputLoop();
    return NULL;
}

/**
 * Creates the search thread and initializes
 * the search thread data structure
 */
void *search_thread_entry(void *arg) {
    u32 thread_num = *(u32*)arg;
    free(arg);
    ThreadData global = copy_global_td();
    ThreadData td = {0};
    td.thread_num = thread_num;
    td.is_helper_thread = thread_num != 0;
    td.search_gen = get_search_generation();
    td.depth = 1; // Depth 0 is a wasted quiescence-only iteration
    td.pos = global.pos;
    // Bring the game history along, otherwise the search cannot
    // recognize repetitions involving the root or earlier game positions
    td.hash_stack = global.hash_stack;

    #ifdef DEBUG_PRINT
    printf("info string Search Thread Starting\n");
    fflush(stdout);
    #endif
    if(td.is_helper_thread) helper_loop(&td); 
    else search_loop(&td);
    return NULL;
}

/*
 * Sets the number of search threads, takes effect on the next search
 */
void set_thread_count(i32 count){
    thread_count = count;
}

/*
 * Total nodes searched by the helpers so far in this search
 */
u64 get_helper_nodes(void){
    u64 total = 0;
    for (i32 i = 1; i < MAX_THREADS; i++) {
        total += atomic_load_explicit(&helper_nodes[i].nodes, memory_order_relaxed);
    }
    return total;
}

/*
 * Reaps the search threads of the previous search. They exit shortly after
 * run_get_best_move goes false; without the join every go leaked a thread.
 */
void join_search_threads(){
    for (i32 i = 0; i < threads_started; i++) {
        pthread_join(search_threads[i], NULL);
    }
    threads_started = 0;
}

void start_search_threads(){
    #ifdef DEBUG_PRINT
    printf("info string starting search threads\n");
    #endif
    for (i32 i = 0; i < MAX_THREADS; i++) helper_nodes[i].nodes = 0;
    // The search recurses deeply and macOS only gives threads 512 KB by default
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, SEARCH_STACK_SIZE);
    for (i32 i = 0; i < thread_count; i++) {
        u32* thread_num = malloc(sizeof(u32));
        if(!thread_num){
            printf("info string Warning: failed to allocate memory in start search threads.\n");
            return;
        }
        *thread_num = i;
        if(pthread_create(&search_threads[i], &attr, search_thread_entry, thread_num)){
            printf("info string Warning: failed to create search thread %d.\n", i);
            free(thread_num);
            return; // Search with the threads that did start
        }
        threads_started++;
    }
}

void stopSearchThreads(){
    #ifdef DEBUG_PRINT
    printf("info string stopping search threads\n");
    #endif
    run_get_best_move = false;
}

i32 launch_threads(void){
    pthread_t input_thread, output_thread;
    if (pthread_create(&input_thread, NULL, input_thread_entry, NULL)) {
        fprintf(stderr, "info string Error creating Input thread\n");
        return 1;
    }
    if (pthread_create(&output_thread, NULL, output_thread_entry, NULL)) {
        fprintf(stderr, "info string Error creating Output thread\n");
        return 1;
    }
    pthread_join(input_thread, NULL);
    pthread_join(output_thread, NULL);
    return 0;
}
