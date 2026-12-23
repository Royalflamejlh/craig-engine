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
#include "transposition.h"
#include "nnue/nnue.h"

// The score limits below are in pawns of the labelling evaluation, see
// label_pawn_value. They have to let positions with a piece or a queen
// more through, or the net never learns what the pieces are worth

// Mate scores and dead won positions make poor training targets
#define DATAGEN_MAX_SCORE     12
#define DATAGEN_MAX_GAME_PLY  200
#define DATAGEN_MAX_DEPTH     20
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

// Depth at which every root move gets its own score in a deep run
#define DATAGEN_MOVES_DEPTH   4

// A recorded position, kept until the game's result is known
typedef struct {
    char fen[128];
    i32 score;
    u8 turn;
    u8 quiet;
    Move best;
    u8 depth_cnt;
    u8 root_cnt;
    Move depth_move[DATAGEN_MAX_DEPTH]; // Best move and score of every depth, the same
    i32 depth_score[DATAGEN_MAX_DEPTH];
    Move root_move[MAX_MOVES];          // Every legal move, only in a deep run
    i32 root_score[MAX_MOVES];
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

static void write_move(FILE* out, Move move){
    i32 from = GET_FROM(move), to = GET_TO(move), flags = GET_FLAGS(move);
    fprintf(out, "%c%d%c%d", 'a' + from % 8, from / 8 + 1, 'a' + to % 8, to / 8 + 1);
    if(flags & PROMOTION) fputc("nbrq"[flags & 0x3], out);
}

static void write_scores(FILE* out, const Move* moves, const i32* scores, i32 count){
    for(i32 i = 0; i < count; i++){
        fputc(i ? ' ' : ';', out);
        write_move(out, moves[i]);
        fprintf(out, ":%d", scores[i]);
    }
}

/*
 * Searches the current position, the position and the undo stack are left
 * as they were
 */
static i32 label_search(ThreadData* td, i32 depth, u8 ply){
    Position prev_pos = td->pos;
    i32 prev_undo_idx = td->undo_stack.idx;
    i32 score = pv_search(td, MIN_EVAL + 1, MAX_EVAL - 1, (i8)depth, ply);
    td->pos = prev_pos;
    td->undo_stack.idx = prev_undo_idx;
    return score;
}

/*
 * One line per position: fen;score;result;kind;best, for the side to move
 *   result  1, 0 or -1, empty when the game was cut off
 *   kind    q when the best move is quiet, n for a capture or a promotion
 * A deep run adds ;depths;moves
 *   depths  "e2e4:35 d2d4:28 ..." best move and score at depth 1, 2, ...
 *   moves   the same for every legal move, at DATAGEN_MOVES_DEPTH
 */
static void write_entry(FILE* out, const DatagenEntry* entry, i32 result){
    fprintf(out, "%s;%d;", entry->fen, entry->score);
    if(result != RESULT_UNKNOWN) fprintf(out, "%d", entry->turn ? result : -result);
    fprintf(out, ";%c;", entry->quiet ? 'q' : 'n');
    write_move(out, entry->best);
    write_scores(out, entry->depth_move, entry->depth_score, entry->depth_cnt);
    write_scores(out, entry->root_move, entry->root_score, entry->root_cnt);
    fputc('\n', out);
}

void run_datagen(u64 target_positions, i32 depth, u32 seed, const char* outpath, u8 deep){
    if(depth < 1 || depth > DATAGEN_MAX_DEPTH){
        printf("info string The depth has to be from 1 to %d\n", DATAGEN_MAX_DEPTH);
        return;
    }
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

            // A deep run learns from how the answer settles with depth and how
            // the moves compare, so nothing may be left over from deeper searches
            if(deep) tt_clear();
            DatagenEntry* entry = &entries[entry_count];
            i32 score = 0;
            Move best = NO_MOVE;
            for(i32 d = 1; d <= depth; d++){
                memset(td->pv_array, 0, sizeof(td->pv_array));
                score = label_search(td, d, 0);
                best = td->pv_array[0];
                if(best == NO_MOVE) best = move_list[rand() % move_count];
                entry->depth_move[d - 1] = best;
                entry->depth_score[d - 1] = score;
            }

            if(ply == 0 && abs(score) > DATAGEN_OPENING_CAP * pawn) break;

            lopsided_plies = abs(score) >= DATAGEN_ADJUDICATE * pawn ? lopsided_plies + 1 : 0;
            if(lopsided_plies >= 2){
                result = score > 0 ? white_view : -white_view;
                break;
            }

            // Not in check and the score inside a sane band. Only quiet positions
            // train the score and count towards the target, the others show what
            // good captures look like
            if(!(td->pos.flags & IN_CHECK) && abs(score) < DATAGEN_MAX_SCORE * pawn){
                PositionToFen(td->pos, entry->fen);
                entry->score = score;
                entry->turn = td->pos.flags & TURN_MASK;
                entry->quiet = !(GET_FLAGS(best) & (CAPTURE | PROMOTION));
                entry->depth_cnt = deep ? depth : 0;
                entry->root_cnt = 0;
                entry->best = best;
                if(deep){
                    tt_clear();
                    for(i32 i = 0; i < move_count; i++){
                        make_move(td, move_list[i]);
                        entry->root_move[i] = move_list[i];
                        entry->root_score[i] = -label_search(td, DATAGEN_MOVES_DEPTH - 1, 1);
                        unmake_move(td, move_list[i]);
                    }
                    entry->root_cnt = move_count;
                }
                entry_count++;
                if(entry->quiet && ++written % 20000 == 0){
                    double elapsed = (double)(millis() - start_millis) / 1000.0;
                    printf("info string datagen %" PRIu64 "/%" PRIu64 " positions, %" PRIu64 " games, %.0f pos/s\n",
                        written, target_positions, games, (double)written / (elapsed > 0 ? elapsed : 1));
                    fflush(stdout);
                    fflush(out);
                }
            }

            make_move(td, best);
        }

        for(i32 i = 0; i < entry_count; i++) write_entry(out, &entries[i], result);
    }

    free(td);
    free(entries);
    fclose(out);
    printf("info string datagen finished: %" PRIu64 " quiet positions from %" PRIu64 " games written to %s\n",
        written, games, outpath);
}
