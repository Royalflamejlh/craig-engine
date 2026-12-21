#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nnue.h"

b32 nnue_active = FALSE;

// Set once any network parses successfully; unlike nnue_active it is
// never cleared, so the UseNNUE option can toggle evaluation back on
static b32 weights_loaded = FALSE;

b32 nnue_weights_loaded(void){
    return weights_loaded;
}

// Default network compiled into the binary, see nnue_net.c
extern const unsigned char nnue_embedded_net[];
extern const unsigned int  nnue_embedded_net_size;

static _Alignas(64) i16 l1_weights[NNUE_INPUT][NNUE_HIDDEN];
static _Alignas(64) i16 l1_biases[NNUE_HIDDEN];
static _Alignas(64) i16 l2_weights[2 * NNUE_HIDDEN];
static i32 l2_bias;

static u32 read_u32(const unsigned char* buf){
    return (u32)buf[0] | ((u32)buf[1] << 8) | ((u32)buf[2] << 16) | ((u32)buf[3] << 24);
}

static i16 read_i16(const unsigned char* buf){
    return (i16)((u16)buf[0] | ((u16)buf[1] << 8));
}

/*
 * Parses a network from a memory buffer, returns TRUE on success
 */
static b32 nnue_parse(const unsigned char* buf, size_t size){
    if(size < 16 || read_u32(buf) != NNUE_MAGIC || read_u32(buf + 4) != NNUE_VERSION
        || read_u32(buf + 8) != NNUE_INPUT){
        printf("info string NNUE network rejected: not a compatible network file\n");
        return FALSE;
    }
    if(read_u32(buf + 12) != NNUE_HIDDEN){
        printf("info string NNUE network rejected: hidden size %u, this build needs %d (NNUE_HIDDEN in types.h)\n",
            read_u32(buf + 12), NNUE_HIDDEN);
        return FALSE;
    }
    const size_t expected = 16
        + (size_t)NNUE_INPUT * NNUE_HIDDEN * 2
        + (size_t)NNUE_HIDDEN * 2
        + (size_t)2 * NNUE_HIDDEN * 2
        + 4;
    if(size != expected){
        printf("info string NNUE network rejected: size %zu, expected %zu\n", size, expected);
        return FALSE;
    }
    buf += 16;
    for(i32 f = 0; f < NNUE_INPUT; f++){
        for(i32 i = 0; i < NNUE_HIDDEN; i++){
            l1_weights[f][i] = read_i16(buf);
            buf += 2;
        }
    }
    for(i32 i = 0; i < NNUE_HIDDEN; i++){
        l1_biases[i] = read_i16(buf);
        buf += 2;
    }
    for(i32 i = 0; i < 2 * NNUE_HIDDEN; i++){
        l2_weights[i] = read_i16(buf);
        buf += 2;
    }
    l2_bias = (i32)read_u32(buf);
    return TRUE;
}

/*
 * Loads a network from a file, returns TRUE on success
 */
b32 nnue_load(const char* path){
    FILE* file = fopen(path, "rb");
    if(file == NULL) return FALSE;

    fseek(file, 0, SEEK_END);
    long file_size = ftell(file);
    fseek(file, 0, SEEK_SET);
    if(file_size <= 0){
        fclose(file);
        return FALSE;
    }

    unsigned char* buf = malloc((size_t)file_size);
    if(buf == NULL){
        fclose(file);
        return FALSE;
    }
    size_t bytes_read = fread(buf, 1, (size_t)file_size, file);
    fclose(file);

    b32 ok = bytes_read == (size_t)file_size && nnue_parse(buf, bytes_read);
    free(buf);
    if(ok){
        nnue_active = TRUE;
        weights_loaded = TRUE;
        printf("info string NNUE network loaded from %s\n", path);
    }
    return ok;
}

/*
 * Loads the network compiled into the binary, returns TRUE on success
 */
b32 nnue_load_embedded(void){
    if(nnue_embedded_net_size == 0) return FALSE;
    if(!nnue_parse(nnue_embedded_net, nnue_embedded_net_size)) return FALSE;
    nnue_active = TRUE;
    weights_loaded = TRUE;
    printf("info string NNUE network loaded (embedded)\n");
    return TRUE;
}

/*
 * Index of the (piece, square) feature from the given perspective
 */
static inline i32 feature_index(i32 piece, i32 square, i32 perspective){
    if(perspective == WHITE) return piece * BOARD_SIZE + square;
    i32 flipped = piece >= BLACK_PAWN ? piece - BLACK_PAWN : piece + BLACK_PAWN;
    return flipped * BOARD_SIZE + (square ^ 56);
}

static inline void acc_add(Accumulator* acc, i32 piece, i32 square){
    const i16* w_white = l1_weights[feature_index(piece, square, WHITE)];
    const i16* w_black = l1_weights[feature_index(piece, square, BLACK)];
    for(i32 i = 0; i < NNUE_HIDDEN; i++) acc->v[WHITE][i] = (i16)(acc->v[WHITE][i] + w_white[i]);
    for(i32 i = 0; i < NNUE_HIDDEN; i++) acc->v[BLACK][i] = (i16)(acc->v[BLACK][i] + w_black[i]);
}

static inline void acc_sub(Accumulator* acc, i32 piece, i32 square){
    const i16* w_white = l1_weights[feature_index(piece, square, WHITE)];
    const i16* w_black = l1_weights[feature_index(piece, square, BLACK)];
    for(i32 i = 0; i < NNUE_HIDDEN; i++) acc->v[WHITE][i] = (i16)(acc->v[WHITE][i] - w_white[i]);
    for(i32 i = 0; i < NNUE_HIDDEN; i++) acc->v[BLACK][i] = (i16)(acc->v[BLACK][i] - w_black[i]);
}

/*
 * Rebuilds the accumulator for the position from scratch
 */
void nnue_refresh(Position* pos){
    if(!nnue_active) return;
    Accumulator* acc = &pos->acc;
    for(i32 i = 0; i < NNUE_HIDDEN; i++){
        acc->v[WHITE][i] = l1_biases[i];
        acc->v[BLACK][i] = l1_biases[i];
    }
    for(i32 square = 0; square < BOARD_SIZE; square++){
        char piece = pos->charBoard[square];
        if(piece == 0) continue;
        acc_add(acc, pieceToIndex[(i32)piece], square);
    }
}

// The moved, captured and castled pieces for a move, described as
// features to remove from and add to the accumulator
typedef struct {
    i32 sub_piece[2], sub_square[2];
    i32 add_piece[2], add_square[2];
    i32 sub_count, add_count;
} FeatureDelta;

/*
 * Collects the feature changes of a move. Runs on move data alone so it
 * serves make and unmake alike: mover_char is the piece that made the
 * move (the pawn for promotions), captured_char the taken piece or 0.
 */
static void compute_delta(Move move, i32 turn, char mover_char, char captured_char, FeatureDelta* delta){
    i32 from  = GET_FROM(move);
    i32 to    = GET_TO(move);
    i32 flags = GET_FLAGS(move);
    i32 mover = pieceToIndex[(i32)mover_char];

    delta->sub_piece[0]  = mover;
    delta->sub_square[0] = from;
    delta->sub_count = 1;
    delta->add_count = 1;
    delta->add_square[0] = to;
    delta->add_piece[0]  = mover;

    if(flags & PROMOTION){
        static const PieceIndex promoted[4] = {WHITE_KNIGHT, WHITE_BISHOP, WHITE_ROOK, WHITE_QUEEN};
        i32 promo = promoted[flags & 0x3] + (turn ? 0 : BLACK_PAWN);
        delta->add_piece[0] = promo;
    }

    switch(flags){
        case EP_CAPTURE: {
            i32 victim_sq = turn ? to - 8 : to + 8;
            delta->sub_piece[1]  = turn ? BLACK_PAWN : WHITE_PAWN;
            delta->sub_square[1] = victim_sq;
            delta->sub_count = 2;
            break;
        }
        case CAPTURE:
        case KNIGHT_PROMO_CAPTURE:
        case BISHOP_PROMO_CAPTURE:
        case ROOK_PROMO_CAPTURE:
        case QUEEN_PROMO_CAPTURE:
            delta->sub_piece[1]  = pieceToIndex[(i32)captured_char];
            delta->sub_square[1] = to;
            delta->sub_count = 2;
            break;
        case KING_CASTLE: {
            i32 rook = turn ? WHITE_ROOK : BLACK_ROOK;
            delta->sub_piece[1]  = rook;
            delta->sub_square[1] = turn ? 7 : 63;
            delta->add_piece[1]  = rook;
            delta->add_square[1] = turn ? 5 : 61;
            delta->sub_count = 2;
            delta->add_count = 2;
            break;
        }
        case QUEEN_CASTLE: {
            i32 rook = turn ? WHITE_ROOK : BLACK_ROOK;
            delta->sub_piece[1]  = rook;
            delta->sub_square[1] = turn ? 0 : 56;
            delta->add_piece[1]  = rook;
            delta->add_square[1] = turn ? 3 : 59;
            delta->sub_count = 2;
            delta->add_count = 2;
            break;
        }
        default:
            break;
    }
}

/*
 * Applies the feature changes of a move to the accumulator. Must be
 * called from _make_move before the board is modified.
 */
void nnue_make_move(Position* pos, Move move){
    if(!nnue_active) return;
    i32 turn = pos->flags & TURN_MASK;
    i32 from = GET_FROM(move);
    i32 to   = GET_TO(move);
    i32 flags = GET_FLAGS(move);
    char captured = flags == EP_CAPTURE ? 0 : pos->charBoard[to];

    FeatureDelta delta;
    compute_delta(move, turn, pos->charBoard[from], captured, &delta);
    for(i32 i = 0; i < delta.sub_count; i++) acc_sub(&pos->acc, delta.sub_piece[i], delta.sub_square[i]);
    for(i32 i = 0; i < delta.add_count; i++) acc_add(&pos->acc, delta.add_piece[i], delta.add_square[i]);
}

/*
 * Reverts the feature changes of a move. Must be called from
 * unmake_move before the board is restored: the mover is read from the
 * destination square. mover_turn is the side that made the move.
 */
void nnue_unmake_move(Position* pos, Move move, char captured, i32 mover_turn){
    if(!nnue_active) return;
    i32 to    = GET_TO(move);
    i32 flags = GET_FLAGS(move);
    char mover = flags & PROMOTION ? (mover_turn ? 'P' : 'p') : pos->charBoard[to];
    if(flags == EP_CAPTURE) captured = 0;

    FeatureDelta delta;
    compute_delta(move, mover_turn, mover, captured, &delta);
    for(i32 i = 0; i < delta.add_count; i++) acc_sub(&pos->acc, delta.add_piece[i], delta.add_square[i]);
    for(i32 i = 0; i < delta.sub_count; i++) acc_add(&pos->acc, delta.sub_piece[i], delta.sub_square[i]);
}

/*
 * Evaluates the position from the accumulator, returns a centipawn
 * score relative to the side to move
 */
i32 nnue_evaluate(const Position* pos){
    i32 stm = pos->flags & TURN_MASK;
    const i16* us   = pos->acc.v[stm];
    const i16* them = pos->acc.v[!stm];

    i32 sum = 0;
    for(i32 i = 0; i < NNUE_HIDDEN; i++){
        i32 clipped = us[i] < 0 ? 0 : (us[i] > NNUE_QA ? NNUE_QA : us[i]);
        sum += clipped * l2_weights[i];
    }
    for(i32 i = 0; i < NNUE_HIDDEN; i++){
        i32 clipped = them[i] < 0 ? 0 : (them[i] > NNUE_QA ? NNUE_QA : them[i]);
        sum += clipped * l2_weights[NNUE_HIDDEN + i];
    }
    sum += l2_bias;

    return (i32)((i64)sum * NNUE_SCALE / (NNUE_QA * NNUE_QB));
}

#ifdef DEBUG
b32 nnue_verify(Position* pos){
    if(!nnue_active) return TRUE;
    Accumulator incremental = pos->acc;
    nnue_refresh(pos);
    b32 ok = memcmp(&incremental, &pos->acc, sizeof(Accumulator)) == 0;
    if(!ok){
        for(i32 p = 0; p < 2; p++){
            for(i32 i = 0; i < NNUE_HIDDEN; i++){
                if(incremental.v[p][i] != pos->acc.v[p][i]){
                    printf("NNUE accumulator mismatch [%s][%d]: %d != %d\n",
                        p == WHITE ? "WHITE" : "BLACK", i,
                        incremental.v[p][i], pos->acc.v[p][i]);
                    break;
                }
            }
        }
    }
    return ok;
}
#endif
