#include <stdio.h>
#include <stdbool.h>
#include <stdio.h>
#include "bitboard/bbutils.h"
#include "search.h"
#include "transposition.h"
#include "bitboard/bitboard.h"
#include "bitboard/magic.h"
#include "hash.h"
#include "evaluator.h"
#include "globals.h"
#include "threads.h"
#include "types.h"
#include "tree.h"
#include "util.h"
#include "masks.h"
#include "nnue/nnue.h"
#include "datagen.h"
#include <stdlib.h>
#include <string.h>

#ifdef RUN_TEST
#include "tests/bbtests.h"
#endif

/*
* Behold the main function
*/
i32 main(i32 argc, char** argv) {
    u8 datagen_mode = argc >= 6 && strcmp(argv[1], "datagen") == 0;

    generateMasks();
    generateMagics();
    initZobrist();

    // Data generation reuses positions heavily, give it a bigger table
    if(init_tt(datagen_mode ? 256 : TT_DEFAULT_MB)){
        printf("info string Warning failed to create transposition table, exiting.\n");
        return -1;
    }
    init_masks();

    // A network next to the engine overrides the embedded one; without
    // either the classical evaluation is used. Load before init_globals
    // so the start position accumulator gets refreshed.
    if(!nnue_load(NNUE_DEFAULT_FILE) && !nnue_load_embedded()){
        printf("info string No NNUE network found, using classical evaluation\n");
    }

    init_globals();

    if(datagen_mode){
        // Usage: craig.engine datagen <positions> <depth> <seed> <outfile>
        run_datagen(strtoull(argv[2], NULL, 10), atoi(argv[3]),
                    (u32)strtoul(argv[4], NULL, 10), argv[5]);
        tt_free();
        free_globals();
        return 0;
    }

    printf("info string Finished start up!\n");

    #ifdef RUN_TEST
    debug_print_search = 1;
    testBB();
    #endif

    #ifdef __PROFILE
    printf("info string In profile mode, playing forever.\r\n");
    fflush(stdout);
    play_self();
    return 0;
    #endif

    #ifdef DEBUG
    debug_print_search = 1;
    #endif

    launch_threads();
    stopSearch();
    // Wait for in-flight search threads before freeing what they use
    join_search_threads();
    printf("info string All threads have finished.\n");
    free_globals();
    tt_free();
    printf("info string All memory freed\n");
    printf("info string Goodbye! :)\n");
    return 0;
}