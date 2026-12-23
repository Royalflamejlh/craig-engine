#include "io.h"
#include <unistd.h>
#include "bitboard/bbutils.h"
#include <stdio.h>
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "types.h"
#include "util.h"
#include "globals.h"
#include "movement.h"
#include "search.h"
#include "threads.h"
#include "transposition.h"
#include "evaluator.h"
#include "params.h"
#include "nnue/nnue.h"

static char isNullMove(char* moveStr){
    if(moveStr == NULL || strlen(moveStr) < 4) return 0;
    for(i32 i = 0; i < 4; i++){
        if(moveStr[i] != '0') return 0;
    }
    return 1;
}

static void skipSpaces(char** input);

/*
 * Parses the "value <n>" part of a spin option, returns FALSE and leaves out
 * untouched when it is missing, not a number or out of range
 */
static u8 parseSpinValue(char* input, const char* name, long min, long max, i32* out) {
    skipSpaces(&input);
    if(strncmp(input, "value", 5) == 0){
        input += 5;
        char* end;
        long value = strtol(input, &end, 10); // Saturates on overflow
        u8 parsed = end != input;
        skipSpaces(&end);
        if(parsed && *end == '\0' && value >= min && value <= max){
            *out = (i32)value;
            return TRUE;
        }
    }
    printf("info string Invalid value for %s, expected %ld to %ld\n", name, min, max);
    return FALSE;
}

static char* trimWhitespace(char* str) {
    char* end;
    while(isspace((unsigned char)*str)) str++;
    if(*str == 0) return str;
    end = str + strlen(str) - 1;
    while(end > str && isspace((unsigned char)*end)) end--;
    end[1] = '\0';
    return str;
}

static void processUCI(void) {
    printf("id name CraigEngine\r\n");
    printf("id author John\r\n");
    printf("option name EvalFile type string default %s\r\n", NNUE_DEFAULT_FILE);
    printf("option name UseNNUE type check default true\r\n");
    printf("option name Hash type spin default %d min 1 max %d\r\n", TT_DEFAULT_MB, TT_MAX_MB);
    printf("option name Threads type spin default 1 min 1 max %d\r\n", MAX_THREADS);
    printf("uciok\r\n");
}

/*
 * Makes sure no search uses the evaluation or the hash table, returns FALSE if
 * one is still running
 */
static b32 idleForOption(const char* name) {
    if(search_in_progress()){
        printf("info string Warning: search running, ignoring %s.\n", name);
        return FALSE;
    }
    // A finished search may still be unwinding, wait for it to let go
    stopSearch();
    join_search_threads();
    return TRUE;
}

/*
 * Handles "setoption name <name> value <value>"
 */
static void processSetOption(char* input) {
    static b32 use_nnue = TRUE; // UseNNUE option, loading a net does not change it

    skipSpaces(&input);
    if(strncmp(input, "name", 4) != 0) return;
    input += 4;
    skipSpaces(&input);

    if(strncmp(input, "EvalFile", 8) == 0){
        input += 8;
        skipSpaces(&input);
        if(strncmp(input, "value", 5) != 0) return;
        input += 5;
        skipSpaces(&input);
        if(*input == '\0') return;
        if(!idleForOption("EvalFile")){
            fflush(stdout);
            return;
        }
        if(nnue_load(trimWhitespace(input))){
            nnue_active = use_nnue;
            tt_clear(); // Holds scores of the old evaluation
            // The stored accumulator was built with the old weights
            ThreadData td = copy_global_td();
            nnue_refresh(&td.pos);
            set_global_td(td);
        } else {
            printf("info string Failed to load NNUE network from %s\n", input);
        }
        fflush(stdout);
    }
    else if(strncmp(input, "UseNNUE", 7) == 0){
        input += 7;
        skipSpaces(&input);
        if(strncmp(input, "value", 5) != 0) return;
        input += 5;
        skipSpaces(&input);
        if(!idleForOption("UseNNUE")){
            fflush(stdout);
            return;
        }
        use_nnue = strncmp(input, "false", 5) != 0;
        if(use_nnue != nnue_active) tt_clear(); // Holds scores of the old evaluation
        if(!use_nnue){
            nnue_active = FALSE;
            printf("info string NNUE evaluation disabled\n");
        }
        else if(nnue_weights_loaded()){
            // The accumulator was not maintained while NNUE was off
            nnue_active = TRUE;
            ThreadData td = copy_global_td();
            nnue_refresh(&td.pos);
            set_global_td(td);
            printf("info string NNUE evaluation enabled\n");
        }
        else printf("info string No NNUE network loaded, cannot enable\n");
        fflush(stdout);
    }
    else if(strncmp(input, "Hash", 4) == 0){
        i32 size_mb;
        if(parseSpinValue(input + 4, "Hash", 1, TT_MAX_MB, &size_mb)){
            if(idleForOption("Hash") && init_tt(size_mb)) printf("info string Keeping the previous table\n");
        }
        fflush(stdout);
    }
    else if(strncmp(input, "Threads", 7) == 0){
        i32 count;
        if(parseSpinValue(input + 7, "Threads", 1, MAX_THREADS, &count)) set_thread_count(count);
        fflush(stdout);
    }
}

static void processIsReady(void) {
    lock_output(); // Can arrive during a search, do not split an info line
    printf("readyok\r\n");
    fflush(stdout);
    unlock_output();
}

static void processMoves(char* str) {
    char* pch;
    char* rest = str; 
    pch = strtok_r(str, " ", &rest);
    
    while (pch != NULL) {
        char* moveStr = trimWhitespace(pch);
        if(isNullMove(moveStr)){
            goto get_next_token;
        }
        //printf("Move String found: %s", moveStr);
        ThreadData td = copy_global_td();
        // Game moves are never unmade; reset the undo index so replaying a
        // long game cannot run off the end of the undo stack
        td.undo_stack.idx = 0;
        Move move = moveStrToType(&td.pos, moveStr);
        if(move == NO_MOVE){ // Never apply an unparseable or illegal move
            printf("info string Warning: ignoring move %s and the rest of the line.\n", moveStr);
            return;
        }
        make_move(&td, move);
        set_global_td(td);
get_next_token:
        pch = strtok_r(NULL, " ", &rest);
    }
}

// GUIs can send negative clock values (e.g. wtime -50 at flag fall),
// which must not wrap around when stored unsigned
static u32 parseTimeToken(const char* token){
    long value = atol(token);
    return value > 0 ? (u32)MIN(value, INT32_MAX) : 0; // A clock and its increment add up in a u32
}

void processGoCommand(char* input) {
    char* token;
    char* saveptr;
    u32 wtime = 0; // Initialize with default values
    u32 winc = 0;
    u32 btime = 0;
    u32 binc = 0;
    u32 movetime = 0;
    u32 movestogo = 0;
    u8 has_clock = FALSE; // A clock can be present and zero
    u8 infinite = FALSE;

    SearchParameters params = {0};
    params.depth = MAX_SEARCH_DEPTH;

    token = strtok_r(input, " ", &saveptr);
    if(token == NULL) infinite = TRUE; // If the user only said "go" then we want to run infinite
    while (token != NULL) {
        if (strncmp(token, "infinite", 8) == 0) {
            infinite = TRUE;
            break;
        } else if (strcmp(token, "wtime") == 0) {
            token = strtok_r(NULL, " ", &saveptr);
            if (token != NULL) {
                wtime = parseTimeToken(token);
                has_clock = TRUE;
            }
        } else if (strcmp(token, "winc") == 0) {
            token = strtok_r(NULL, " ", &saveptr);
            if (token != NULL) {
                winc = parseTimeToken(token);
                has_clock = TRUE;
            }
        } else if (strcmp(token, "btime") == 0) {
            token = strtok_r(NULL, " ", &saveptr);
            if (token != NULL) {
                btime = parseTimeToken(token);
                has_clock = TRUE;
            }
        } else if (strcmp(token, "binc") == 0) {
            token = strtok_r(NULL, " ", &saveptr);
            if (token != NULL) {
                binc = parseTimeToken(token);
                has_clock = TRUE;
            }
        } else if (strcmp(token, "movetime") == 0) {
            token = strtok_r(NULL, " ", &saveptr);
            if (token != NULL) {
                movetime = MAX(parseTimeToken(token), 1);
            }
        } else if (strcmp(token, "movestogo") == 0) {
            token = strtok_r(NULL, " ", &saveptr);
            if (token != NULL) {
                movestogo = parseTimeToken(token);
            }
        }else if (strcmp(token, "depth") == 0) {
            token = strtok_r(NULL, " ", &saveptr);
            if (token != NULL) {
                long depth = atol(token);
                if(depth < 1) depth = 1;
                if(depth > MAX_SEARCH_DEPTH) depth = MAX_SEARCH_DEPTH;
                params.depth = (u32)depth;
            }
        }else if (strcmp(token, "nodes") == 0) {
            token = strtok_r(NULL, " ", &saveptr);
            if (token != NULL) {
                long long nodes = atoll(token);
                params.nodes = nodes > 0 ? (u64)nodes : 1;
            }
        }else if (strcmp(token, "mate") == 0) {
            token = strtok_r(NULL, " ", &saveptr);
            if (token != NULL) {
                // The mate is on ply 2n - 1
                long moves = atol(token);
                if(moves < 1) moves = 1;
                if(moves > MAX_SEARCH_DEPTH) moves = MAX_SEARCH_DEPTH;
                params.depth = MIN(params.depth, 2 * (u32)moves - 1 + MATE_DEPTH_MARGIN);
            }
        }else if (strcmp(token, "perft") == 0) {
            token = strtok_r(NULL, " ", &saveptr);
            if (token != NULL) {
                ThreadData temp_td = {0};
                temp_td.pos = copy_global_position();
                perft(&temp_td, atol(token), TRUE);
            }
            return;
        } else if (strncmp(token, "perft", 5) == 0) {
            ThreadData temp_td = {0};
            temp_td.pos = copy_global_position();
            perft(&temp_td, MAX_DEPTH, TRUE);
            return;
        }
        token = strtok_r(NULL, " ", &saveptr);
    }

    params.infinite = infinite;
    if(infinite) params.nodes = 0;
    if(infinite == TRUE || (movetime == 0 && !has_clock)){
        // Searches limited by depth or nodes only have no time limit either
        params.rec_time = 0;
        params.max_time = 0;
        params.can_shorten = FALSE;
    } else if(movetime != 0){
        params.max_time = movetime;
        params.rec_time = movetime;
        params.can_shorten = FALSE;
    } else{
        params.max_time = calculate_max_search_time(wtime, winc, btime, binc, movestogo, copy_global_position().flags & WHITE_TURN);
        params.rec_time = calculate_rec_search_time(wtime, winc, btime, binc, movestogo, copy_global_position().flags & WHITE_TURN);
        params.can_shorten = TRUE;
    }
    
    start_search(params);
}

static void skipSpaces(char** input){
    while(**input == ' ') (*input)++;
}

// Nothing in the engine works without exactly one king per side. Follows
// fen_to_position, which leaves out pieces that are not on the board
static b32 hasBothKings(const char* fen){
    i32 white = 0, black = 0, square = 56;
    for(; *fen && *fen != ' '; fen++){
        if(*fen == '/') square -= 16;
        else if(*fen >= '1' && *fen <= '8') square += *fen - '0';
        else if(square < 0 || square > 63) break;
        else {
            white += *fen == 'K';
            black += *fen == 'k';
            square++;
        }
    }
    return white == 1 && black == 1;
}

static i32 processInput(char* input){
    // Strip the line ending once so the fixed +N skips below can never
    // step past the terminator into stale buffer contents
    input[strcspn(input, "\r\n")] = '\0';

    if (strncmp(input, "uci", 3) == 0) {
        input += 3;
        if(strncmp(input, "newgame", 7) == 0){
            // Entries (and their stored mate distances) from the previous
            // game are stale, and aging only decides what to replace
            stopSearch();
            join_search_threads();
            tt_clear();
            return 0;
        }
        processUCI();
        fflush(stdout);
        return 0;
    }
    else if (strncmp(input, "isready", 7) == 0) {
        processIsReady();
        fflush(stdout);
        return 0;
    }
    else if (strncmp(input, "position", 8) == 0) {
        input += 8;
        skipSpaces(&input);
        stopSearch();
        if (strncmp(input, "startpos", 8) == 0) {
            input += 8;
            set_global_position(fen_to_position(START_FEN));
        }
        else if (strncmp(input, "fen", 3) == 0) {
            input += 3;
            skipSpaces(&input);
            if(!hasBothKings(input)){
                printf("info string Warning: ignoring a position without one king each.\n");
                fflush(stdout);
                return 0;
            }
            set_global_position(fen_to_position(input));
            while (*input != 'm' && *input != '\0') {
                input++;
            }
        }
        skipSpaces(&input);
        if (strncmp(input, "moves", 5) == 0) {
            input += 5;
            skipSpaces(&input);
            processMoves(input);
        }
        fflush(stdout);
    }
    else if (strncmp(input, "go", 2) == 0) {
        craig_trace("go received: %s", input);
        if(run_get_best_move){ // A second go would race the running search
            printf("info string Warning: search already running, ignoring go.\n");
            return 0;
        }
        input += 2;
        skipSpaces(&input);
        processGoCommand(input);
    }
    else if (strncmp(input, "setoption", 9) == 0){
        input += 9;
        processSetOption(input);
    }
    else if (strncmp(input, "eval", 4) == 0){
        // Not part of UCI: prints the static evaluation, used by the
        // training tools to cross check the network
        Position tempPos = copy_global_position();
        printf("info string eval %d\r\n", eval_position(&tempPos));
        if(nnue_has_head(NNUE_UNCERTAINTY)){
            printf("info string heads");
            for(i32 h = NNUE_UNCERTAINTY; h < NNUE_HEADS; h++) printf(" %d", nnue_head(&tempPos, h));
            printf("\r\n");
        }
        if(nnue_has_policy()){
            Move moves[MAX_MOVES];
            i32 scores[MAX_MOVES];
            u32 count = generateLegalMoves(&tempPos, moves);
            nnue_policy(&tempPos, moves, scores, count);
            printf("info string policy");
            for(u32 i = 0; i < count; i++){
                printf(" ");
                printMoveShort(moves[i]);
                printf(":%d", scores[i]);
            }
            printf("\r\n");
        }
        fflush(stdout);
    }
    else if (strncmp(input, "stop", 4) == 0){
        #ifdef DEBUG_PRINT
        printf("info string Stopping\n");
        #endif
        // Only answer with a bestmove if a search was actually running and
        // nothing else (timer, soft stop) already claimed the announcement
        wait_for_first_move();
        if(run_get_best_move) try_finalize_search();
        stopSearch();
    }
    else if (strncmp(input, "quit", 4) == 0){
        printf("info string Closing Engine\n");
        fflush(stdout);
        stopSearch();
        run_program = FALSE;
        return 0;
    }
    #ifdef DEBUG
    else if (strncmp(input, "debug", 5) == 0){
        input += 5;
        skipSpaces(&input);
        if (strncmp(input, "pos", 3) == 0) {
            printPosition(copy_global_position(), TRUE);
        }
        else if (strncmp(input, "bestmove", 8) == 0) {
            printf("Current bestmove is: ");
            printMove(get_global_best_move());
            printf("\n");
        }
        else if (strncmp(input, "list moves", 10) == 0) {
            Move debug_moves[MAX_MOVES];
            Position tempPos = copy_global_position();
            u32 size = generateLegalMoves(&tempPos, debug_moves);
            printf("Moves: \n");
            for(u32 i = 0; i < size; i++){
                printMove(debug_moves[i]);
                printf("\n");
            }
        }
        else if (strncmp(input, "eval", 4) == 0){
            Position tempPos = copy_global_position();
            printf("Eval: %d\n", eval_position(&tempPos));
        }
        else if (strncmp(input, "play move", 4) == 0){
            printf("Making move: ");
            printMove(get_global_best_move());
            printf("\n");
            ThreadData td = copy_global_td();
            make_move(&td, get_global_best_move());
            set_global_td(td);
        }

    }
    #endif
    return 0;
}

i32 inputLoop(){
    // Grown on demand: a position command replaying a long game can
    // far exceed a fixed line buffer, and splitting it misparses moves
    size_t cap = 4096;
    char* input = malloc(cap);
    if(input == NULL) return -1;

    while (run_program) {
        size_t len = 0;
        input[0] = '\0';
        u8 got_line = FALSE;
        while (fgets(input + len, (int)(cap - len), stdin) != NULL) {
            len += strlen(input + len);
            if (len > 0 && input[len - 1] == '\n') {
                got_line = TRUE;
                break;
            }
            if (cap - len >= 2) { // EOF ended the line early
                got_line = TRUE;
                break;
            }
            char* new_input = realloc(input, cap * 2); // Line filled the buffer
            if (new_input == NULL) break;
            input = new_input;
            cap *= 2;
        }
        if (!got_line) {
            // stdin closed without a quit: shut everything down, otherwise
            // the output loop spins forever and the process never exits
            stopSearch();
            run_program = FALSE;
            break;
        }
        if(processInput(input)){
            break;
        }
    }
    free(input);
    return 0;
}

i32 outputLoop(){
    while(run_program){
        print_search_info();
        usleep(1000); // Poll for new info without pegging a core
    }
    return 0;
}