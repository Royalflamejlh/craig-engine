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
    // Training data gets classical labels unless told otherwise, a network
    // would pass its own mistakes on to the next one
    u8 classical_labels = datagen_mode && (argc < 7 || strcmp(argv[6], "classical") == 0);
    if(datagen_mode && !classical_labels && strcmp(argv[6], "net") != 0){
        printf("info string Unknown labels %s, use classical or net\n", argv[6]);
        return -1;
    }

    // Clears the table for every position, so that one has to be small
    u8 deep = datagen_mode && argc >= 8 && strcmp(argv[7], "deep") == 0;

    generateMasks();
    generateMagics();
    initZobrist();

    // Data generation reuses positions heavily, give it a bigger table
    if(init_tt(deep ? 8 : datagen_mode ? 256 : TT_DEFAULT_MB)){
        printf("info string Warning failed to create transposition table, exiting.\n");
        return -1;
    }
    init_masks();

    // A network next to the engine overrides the embedded one; without
    // either the classical evaluation is used. Load before init_globals
    // so the start position accumulator gets refreshed.
    if(!classical_labels && !nnue_load(NNUE_DEFAULT_FILE) && !nnue_load_embedded()){
        printf("info string No NNUE network found, using classical evaluation\n");
        if(datagen_mode) return -1;
    }

    init_globals();

    if(datagen_mode){
        // Usage: craig.engine datagen <positions> <depth> <seed> <outfile> [classical|net] [deep]
        run_datagen(strtoull(argv[2], NULL, 10), atoi(argv[3]),
                    (u32)strtoul(argv[4], NULL, 10), argv[5],
                    deep);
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