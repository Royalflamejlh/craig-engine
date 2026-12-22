#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "datagen.h"
#include "bitboard/bbutils.h"
#include "movement.h"
#include "globals.h"
#include "tree.h"
#include "util.h"
#include "evaluator.h"
#include "params.h"
#include "nnue/nnue.h"

// The score limits below are in pawns of the labelling evaluation, see
// label_pawn_value. They have to let positions with a piece or a queen
// more through, or the net never learns what the pieces are worth

// Mate scores and dead won positions make poor training targets
#define DATAGEN_MAX_SCORE     12
#define DATAGEN_MAX_GAME_PLY  200
#define DATAGEN_MIN_OPENING   6
#define DATAGEN_MAX_OPENING   11

// Random openings are the main source of material imbalances. Keep those
// that lost a piece or two, throw the hopeless ones away
#define DATAGEN_OPENING_CAP   7

// Stop the game once the score stays this lopsided, the mop-up
// positions add nothing new
#define DATAGEN_ADJUDICATE    10

/*
 * What a pawn is worth in the units of the labels. The classical evaluation
 * has it as a constant, for a network it is the average change from taking
 * one Black pawn off the start position
 */
static i32 label_pawn_value(void){
    if(!nnue_active) return PawnValue;
    Position pos = fen_to_position(START_FEN);
    i32 base = eval_position(&pos);
    i32 sum = 0;
    for(i32 file = 0; file < 8; file++){
        char fen[] = START_FEN;
        fen[9 + file] = '1'; // The pawns follow "rnbqkbnr/"
        pos = fen_to_position(fen);
        sum += eval_position(&pos) - base;
    }
    return sum / 8;
}

// A recorded position, kept until the game's result is known
typedef struct {
    char fen[128];
    i32 score;
    u8 turn;
} DatagenEntry;

// White's view of a finished game
#define RESULT_UNKNOWN 2

/*
 * Plays random moves from the start position, returns FALSE when the
 * opening ended the game early
 */
static u8 play_random_opening(ThreadData* td){
    Move move_list[MAX_MOVES];
    i32 plies = DATAGEN_MIN_OPENING + rand() % (DATAGEN_MAX_OPENING - DATAGEN_MIN_OPENING + 1);
    for(i32 i = 0; i < plies; i++){
        i32 move_count = generateLegalMoves(&td->pos, move_list);
        if(move_count == 0) return FALSE;
        make_move(td, move_list[rand() % move_count]);
    }
    return generateLegalMoves(&td->pos, move_list) != 0;
}

void run_datagen(u64 target_positions, i32 depth, u32 seed, const char* outpath){
    FILE* out = fopen(outpath, "w");
    if(out == NULL){
        printf("info string Failed to open %s for writing\n", outpath);
        return;
    }
    srand(seed);

    const i32 pawn = label_pawn_value();
    printf("info string datagen labels: %s evaluation, %d per pawn\n", nnue_active ? "net" : "classical", pawn);
    if(pawn <= 0){
        printf("info string The network does not value a pawn, it can not label positions\n");
        fclose(out);
        return;
    }

    // The search functions bail out through exit_search when no search
    // is supposed to run, this loop drives them directly
    run_get_best_move = TRUE;

    ThreadData* td = malloc(sizeof(ThreadData));
    DatagenEntry* entries = malloc(DATAGEN_MAX_GAME_PLY * sizeof(DatagenEntry));
    if(td == NULL || entries == NULL){
        free(td);
        free(entries);
        fclose(out);
        return;
    }

    u64 written = 0;
    u64 games = 0;
    u64 start_millis = millis();
    while(written < target_positions){
        memset(td, 0, sizeof(ThreadData));
        td->thread_num = 1;
        td->pos = fen_to_position(START_FEN);
        td->hash_stack.hash[0] = td->pos.hash;
        if(!play_random_opening(td)) continue;
        games++;

        i32 lopsided_plies = 0;
        i32 entry_count = 0;
        // Stays unknown when the game hits the ply limit or the data is complete
        i32 result = RESULT_UNKNOWN;
        for(i32 ply = 0; ply < DATAGEN_MAX_GAME_PLY && written < target_positions; ply++){
            Move move_list[MAX_MOVES];
            i32 move_count = generateLegalMoves(&td->pos, move_list);
            i32 white_view = td->pos.flags & WHITE_TURN ? 1 : -1;
            if(move_count == 0){
                result = td->pos.flags & IN_CHECK ? -white_view : 0;
                break;
            }
            if(td->pos.halfmove_clock >= 100 || isInsufficient(&td->pos) || isRepetition(td)){
                result = 0;
                break;
            }

            // The search walks the position and undo stack, restore both
            memset(td->pv_array, 0, sizeof(td->pv_array));
            Position prev_pos = td->pos;
            i32 prev_undo_idx = td->undo_stack.idx;
            i32 score = pv_search(td, MIN_EVAL + 1, MAX_EVAL - 1, (i8)depth, 0);
            td->pos = prev_pos;
            td->undo_stack.idx = prev_undo_idx;

            Move best = td->pv_array[0];
            if(best == NO_MOVE) best = move_list[rand() % move_count];

            if(ply == 0 && abs(score) > DATAGEN_OPENING_CAP * pawn) break;

            lopsided_plies = abs(score) >= DATAGEN_ADJUDICATE * pawn ? lopsided_plies + 1 : 0;
            if(lopsided_plies >= 2){
                result = score > 0 ? white_view : -white_view;
                break;
            }

            // Record quiet positions only: not in check, no capture or
            // promotion pending, score inside a sane band
            if(!(td->pos.flags & IN_CHECK)
                && GET_FLAGS(best) <= DOUBLE_PAWN_PUSH
                && abs(score) < DATAGEN_MAX_SCORE * pawn){
                DatagenEntry* entry = &entries[entry_count++];
                PositionToFen(td->pos, entry->fen);
                entry->score = score;
                entry->turn = td->pos.flags & TURN_MASK;
                written++;
                if(written % 20000 == 0){
                    double elapsed = (double)(millis() - start_millis) / 1000.0;
                    printf("info string datagen %" PRIu64 "/%" PRIu64 " positions, %" PRIu64 " games, %.0f pos/s\n",
                        written, target_positions, games, (double)written / (elapsed > 0 ? elapsed : 1));
                    fflush(stdout);
                    fflush(out);
                }
            }

            make_move(td, best);
        }

        for(i32 i = 0; i < entry_count; i++){
            fprintf(out, "%s;%d", entries[i].fen, entries[i].score);
            if(result != RESULT_UNKNOWN) fprintf(out, ";%d", entries[i].turn ? result : -result);
            fprintf(out, "\n");
        }
    }

    free(td);
    free(entries);
    fclose(out);
    printf("info string datagen finished: %" PRIu64 " positions from %" PRIu64 " games written to %s\n",
        written, games, outpath);
}
