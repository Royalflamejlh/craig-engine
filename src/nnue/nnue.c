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

typedef i16 Row[NNUE_HIDDEN];

static Row* l1_weights = NULL; // NNUE_INPUT rows for every king area
static void* l1_block = NULL;  // The allocation they are in
static _Alignas(64) i16 l1_biases[NNUE_HIDDEN];
static _Alignas(64) i16 l2_weights[NNUE_HEADS][NNUE_MAX_BUCKETS][2 * NNUE_HIDDEN];
static i32 l2_bias[NNUE_HEADS][NNUE_MAX_BUCKETS];
static _Alignas(64) i16 policy_weights[NNUE_POLICY][2 * NNUE_HIDDEN];
static i32 policy_bias[NNUE_POLICY];

static u8  king_areas[BOARD_SIZE]; // Of each king square, seen from the own side
static b32 mirror, screlu, has_policy;
static u32 bucket_count = 1, head_count = 1;

static u32 read_u32(const unsigned char* buf){
    return (u32)buf[0] | ((u32)buf[1] << 8) | ((u32)buf[2] << 16) | ((u32)buf[3] << 24);
}

static i16 read_i16(const unsigned char* buf){
    return (i16)((u16)buf[0] | ((u16)buf[1] << 8));
}

static const unsigned char* read_row(const unsigned char* buf, i16* out, i32 count){
    for(i32 i = 0; i < count; i++, buf += 2) out[i] = read_i16(buf);
    return buf;
}

/*
 * The output sums are 32 bit. Checks that no activations can overflow them
 */
static b32 fits_i32(const i16* weights, i64 bias, i64 max_activation){
    i64 low = 0, high = 0;
    for(i32 i = 0; i < 2 * NNUE_HIDDEN; i++){
        if(weights[i] < 0) low += weights[i];
        else high += weights[i];
    }
    return high * max_activation + llabs(bias) <= INT32_MAX && -low * max_activation + llabs(bias) <= INT32_MAX;
}

/*
 * Parses a network from a memory buffer, returns TRUE on success. The network
 * in use is only replaced once nothing can go wrong any more
 */
static b32 nnue_parse(const unsigned char* buf, size_t size){
    const u32 version = size >= 16 ? read_u32(buf + 4) : 0;
    if(size < 16 || read_u32(buf) != NNUE_MAGIC || read_u32(buf + 8) != NNUE_INPUT
        || (version != NNUE_VERSION && version != NNUE_VERSION_2)
        || (version == NNUE_VERSION_2 && size < 96)){
        printf("info string NNUE network rejected: not a compatible network file\n");
        return FALSE;
    }
    if(read_u32(buf + 12) != NNUE_HIDDEN){
        printf("info string NNUE network rejected: hidden size %u, this build needs %d (NNUE_HIDDEN in types.h)\n",
            read_u32(buf + 12), NNUE_HIDDEN);
        return FALSE;
    }
    u32 flags = 0, areas = 1, buckets = 1, heads = 1;
    u8 new_areas[BOARD_SIZE] = {0};
    if(version == NNUE_VERSION_2){
        flags   = read_u32(buf + 16);
        areas   = read_u32(buf + 20);
        buckets = read_u32(buf + 24);
        heads   = read_u32(buf + 28);
        memcpy(new_areas, buf + 32, BOARD_SIZE);
        b32 ok = !(flags & ~(NNUE_FLAG_SCRELU | NNUE_FLAG_MIRROR | NNUE_FLAG_POLICY))
            && areas >= 1 && areas <= NNUE_MAX_AREAS && buckets >= 1 && buckets <= NNUE_MAX_BUCKETS
            && heads >= 1 && heads <= NNUE_HEADS;
        for(i32 i = 0; i < BOARD_SIZE; i++) ok = ok && new_areas[i] < areas;
        if(!ok){
            printf("info string NNUE network rejected: it needs features this build does not have\n");
            return FALSE;
        }
    }
    const size_t header = version == NNUE_VERSION_2 ? 96 : 16;
    const size_t output = (size_t)2 * NNUE_HIDDEN * 2 + 4;
    const size_t expected = header
        + (size_t)areas * NNUE_INPUT * NNUE_HIDDEN * 2
        + (size_t)NNUE_HIDDEN * 2
        + output * heads * buckets
        + (flags & NNUE_FLAG_POLICY ? output * NNUE_POLICY : 0);
    if(size != expected){
        printf("info string NNUE network rejected: size %zu, expected %zu\n", size, expected);
        return FALSE;
    }

    // The sums of the output layers are checked in the file itself
    const i64 max_activation = flags & NNUE_FLAG_SCRELU ? NNUE_QA * NNUE_QA : NNUE_QA;
    const unsigned char* l2 = buf + header + ((size_t)areas * NNUE_INPUT + 1) * NNUE_HIDDEN * 2;
    const unsigned char* policy = l2 + output * heads * buckets;
    for(u32 i = 0; i < heads * buckets + (flags & NNUE_FLAG_POLICY ? NNUE_POLICY : 0); i++){
        const u32 outputs = heads * buckets;
        i16 row[2 * NNUE_HIDDEN];
        read_row(i < outputs ? l2 + (size_t)i * 4 * NNUE_HIDDEN : policy + (size_t)(i - outputs) * 4 * NNUE_HIDDEN,
            row, 2 * NNUE_HIDDEN);
        const unsigned char* bias = i < outputs ? l2 + (size_t)outputs * 4 * NNUE_HIDDEN + 4 * (size_t)i
            : policy + (size_t)NNUE_POLICY * 4 * NNUE_HIDDEN + 4 * (size_t)(i - outputs);
        if(!fits_i32(row, (i32)read_u32(bias), max_activation)){
            printf("info string NNUE network rejected: its output weights are too large\n");
            return FALSE;
        }
    }

    // Aligned by hand, Windows has no aligned_alloc
    void* new_block = malloc((size_t)areas * NNUE_INPUT * sizeof(Row) + 63);
    if(new_block == NULL) return FALSE;
    free(l1_block);
    l1_block = new_block;
    l1_weights = (Row*)(((uintptr_t)new_block + 63) & ~(uintptr_t)63);

    buf += header;
    for(u32 f = 0; f < areas * NNUE_INPUT; f++) buf = read_row(buf, l1_weights[f], NNUE_HIDDEN);
    buf = read_row(buf, l1_biases, NNUE_HIDDEN);
    for(u32 h = 0; h < heads; h++)
        for(u32 b = 0; b < buckets; b++) buf = read_row(buf, l2_weights[h][b], 2 * NNUE_HIDDEN);
    for(u32 h = 0; h < heads; h++)
        for(u32 b = 0; b < buckets; b++, buf += 4) l2_bias[h][b] = (i32)read_u32(buf);
    has_policy = (flags & NNUE_FLAG_POLICY) != 0;
    if(has_policy){
        for(i32 i = 0; i < NNUE_POLICY; i++) buf = read_row(buf, policy_weights[i], 2 * NNUE_HIDDEN);
        for(i32 i = 0; i < NNUE_POLICY; i++, buf += 4) policy_bias[i] = (i32)read_u32(buf);
    }
    memcpy(king_areas, new_areas, sizeof(king_areas));
    mirror = (flags & NNUE_FLAG_MIRROR) != 0;
    screlu = (flags & NNUE_FLAG_SCRELU) != 0;
    bucket_count = buckets;
    head_count = heads;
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
 * The king area a perspective belongs to: which first layer weights it uses,
 * times two, plus one when its board is mirrored. Only changes with a move of
 * the own king, the perspective has to be rebuilt then
 */
static inline i32 king_area(const Position* pos, i32 perspective){
    i32 square = __builtin_ctzll(pos->king[perspective]);
    if(perspective == BLACK) square ^= 56;
    i32 flip = mirror && (square & 7) > 3;
    return king_areas[flip ? square ^ 7 : square] * 2 + flip;
}

/*
 * Index of the (piece, square) feature from the given perspective
 */
static inline i32 feature_index(i32 piece, i32 square, i32 perspective, i32 area){
    if(perspective == BLACK){
        piece = piece >= BLACK_PAWN ? piece - BLACK_PAWN : piece + BLACK_PAWN;
        square ^= 56;
    }
    if(area & 1) square ^= 7;
    return (area >> 1) * NNUE_INPUT + piece * BOARD_SIZE + square;
}

static void refresh_perspective(Position* pos, i32 perspective, i32 area){
    i16* restrict v = pos->acc.v[perspective];
    pos->acc.area[perspective] = area;
    memcpy(v, l1_biases, sizeof(l1_biases));
    for(u64 pieces = pos->color[0] | pos->color[1]; pieces; pieces &= pieces - 1){
        i32 square = __builtin_ctzll(pieces);
        const i16* w = l1_weights[feature_index(pieceToIndex[(i32)pos->charBoard[square]], square, perspective, area)];
        for(i32 i = 0; i < NNUE_HIDDEN; i++) v[i] = (i16)(v[i] + w[i]);
    }
}

/*
 * Moves one perspective of the accumulator by one move, in a single pass
 * over memory. With undo set the move is taken back instead.
 */
static void acc_apply(Accumulator* acc, i32 p, const FeatureDelta* delta, b32 undo){
    const u8* sub_piece  = undo ? delta->add_piece  : delta->sub_piece;
    const u8* sub_square = undo ? delta->add_square : delta->sub_square;
    const u8* add_piece  = undo ? delta->sub_piece  : delta->add_piece;
    const u8* add_square = undo ? delta->sub_square : delta->add_square;
    i32 sub_count = undo ? delta->add_count : delta->sub_count;
    i32 add_count = undo ? delta->sub_count : delta->add_count;

    const i32 area = acc->area[p];
    i16* restrict v = acc->v[p];
    const i16* s0 = l1_weights[feature_index(sub_piece[0], sub_square[0], p, area)];
    const i16* a0 = l1_weights[feature_index(add_piece[0], add_square[0], p, area)];
    const i16* s1 = sub_count == 2 ? l1_weights[feature_index(sub_piece[1], sub_square[1], p, area)] : NULL;
    const i16* a1 = add_count == 2 ? l1_weights[feature_index(add_piece[1], add_square[1], p, area)] : NULL;

    if(s1 && a1)  for(i32 i = 0; i < NNUE_HIDDEN; i++) v[i] = (i16)(v[i] - s0[i] + a0[i] - s1[i] + a1[i]);
    else if(s1)   for(i32 i = 0; i < NNUE_HIDDEN; i++) v[i] = (i16)(v[i] - s0[i] + a0[i] - s1[i]);
    else if(a1)   for(i32 i = 0; i < NNUE_HIDDEN; i++) v[i] = (i16)(v[i] - s0[i] + a0[i] + a1[i]);
    else          for(i32 i = 0; i < NNUE_HIDDEN; i++) v[i] = (i16)(v[i] - s0[i] + a0[i]);
}

/*
 * Brings the accumulator up to date with the board. Its area can also be out
 * of date without pending moves, after a king move was taken back
 */
static inline void acc_update(Position* pos){
    for(i32 p = 0; p < 2; p++){
        i32 area = king_area(pos, p);
        if(area != pos->acc.area[p]) refresh_perspective(pos, p, area);
        else for(i32 i = 0; i < pos->acc_pending_cnt; i++) acc_apply(&pos->acc, p, &pos->acc_pending[i], FALSE);
    }
    pos->acc_pending_cnt = 0;
}

/*
 * Rebuilds the accumulator for the position from scratch
 */
void nnue_refresh(Position* pos){
    pos->acc_pending_cnt = 0;
    if(!nnue_active) return;
    for(i32 p = 0; p < 2; p++) refresh_perspective(pos, p, king_area(pos, p));
}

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
 * Notes the feature changes of a move. Many positions are left again without
 * being evaluated, so the accumulator is only updated by nnue_evaluate. Must
 * be called from _make_move before the board is modified.
 */
void nnue_make_move(Position* pos, Move move){
    if(!nnue_active) return;
    i32 turn = pos->flags & TURN_MASK;
    i32 from = GET_FROM(move);
    i32 to   = GET_TO(move);
    i32 flags = GET_FLAGS(move);
    char captured = flags == EP_CAPTURE ? 0 : pos->charBoard[to];

    if(pos->acc_pending_cnt == NNUE_MAX_PENDING) acc_update(pos);
    compute_delta(move, turn, pos->charBoard[from], captured, &pos->acc_pending[pos->acc_pending_cnt++]);
}

/*
 * Reverts the feature changes of a move. Must be called from
 * unmake_move before the board is restored: the mover is read from the
 * destination square. mover_turn is the side that made the move.
 */
void nnue_unmake_move(Position* pos, Move move, char captured, i32 mover_turn){
    if(!nnue_active) return;
    if(pos->acc_pending_cnt > 0){ // The accumulator never saw this move
        pos->acc_pending_cnt--;
        return;
    }
    i32 to    = GET_TO(move);
    i32 flags = GET_FLAGS(move);
    char mover = flags & PROMOTION ? (mover_turn ? 'P' : 'p') : pos->charBoard[to];
    if(flags == EP_CAPTURE) captured = 0;

    FeatureDelta delta;
    compute_delta(move, mover_turn, mover, captured, &delta);
    for(i32 p = 0; p < 2; p++) acc_apply(&pos->acc, p, &delta, TRUE);
}

/*
 * Weighted sum of one half of the clipped activations
 */
static inline i32 crelu_sum(const i16* restrict v, const i16* restrict w){
    i32 sum = 0;
    for(i32 i = 0; i < NNUE_HIDDEN; i++){
        i16 clipped = v[i] < 0 ? 0 : (v[i] > NNUE_QA ? NNUE_QA : v[i]);
        sum += clipped * w[i];
    }
    return sum;
}

static inline i32 screlu_sum(const i16* restrict v, const i16* restrict w){
    i32 sum = 0;
    for(i32 i = 0; i < NNUE_HIDDEN; i++){
        i16 clipped = v[i] < 0 ? 0 : (v[i] > NNUE_QA ? NNUE_QA : v[i]);
        sum += clipped * w[i] * clipped;
    }
    return sum;
}

/*
 * Runs one output of the network on an accumulator that is up to date,
 * scaled by NNUE_QA * NNUE_QB
 */
static inline i32 output_sum(const Position* pos, const i16* weights, i32 bias){
    i32 stm = pos->flags & TURN_MASK;
    const i16* us   = pos->acc.v[stm];
    const i16* them = pos->acc.v[!stm];
    if(screlu) return (screlu_sum(us, weights) + screlu_sum(them, weights + NNUE_HIDDEN)) / NNUE_QA + bias;
    return crelu_sum(us, weights) + crelu_sum(them, weights + NNUE_HIDDEN) + bias;
}

/*
 * Output weights by the number of pieces left, 2 to 32
 */
static inline u32 output_bucket(const Position* pos){
    if(bucket_count == 1) return 0;
    return (u32)(__builtin_popcountll(pos->color[0] | pos->color[1]) - 1) * bucket_count / 32;
}

static i32 run_head(Position* pos, NnueHead head){
    acc_update(pos);
    u32 bucket = output_bucket(pos);
    i64 sum = output_sum(pos, l2_weights[head][bucket], l2_bias[head][bucket]);
    return (i32)(sum * NNUE_SCALE / (NNUE_QA * NNUE_QB));
}

/*
 * Evaluates the position from the accumulator, relative to the side to move
 */
i32 nnue_evaluate(Position* pos){
    return run_head(pos, NNUE_SCORE);
}

b32 nnue_has_head(NnueHead head){
    return nnue_active && head < head_count;
}

i32 nnue_head(Position* pos, NnueHead head){
    return nnue_has_head(head) ? run_head(pos, head) : 0;
}

b32 nnue_has_policy(void){
    return nnue_active && has_policy;
}

void nnue_policy(Position* pos, const Move* moves, i32* scores, u32 count){
    acc_update(pos);
    i32 stm = pos->flags & TURN_MASK;
    i32 flip = (stm == BLACK ? 56 : 0) ^ (pos->acc.area[stm] & 1 ? 7 : 0);
    for(u32 i = 0; i < count; i++){
        i32 type = pieceToIndex[(i32)pos->charBoard[GET_FROM(moves[i])]] % BLACK_PAWN;
        i32 index = type * BOARD_SIZE + (GET_TO(moves[i]) ^ flip);
        scores[i] = output_sum(pos, policy_weights[index], policy_bias[index]);
    }
}

#ifdef DEBUG
b32 nnue_verify(Position* pos){
    if(!nnue_active) return TRUE;
    // Work on copies, so that the pending moves stay pending
    Position updated = *pos, fresh = *pos;
    acc_update(&updated);
    nnue_refresh(&fresh);
    b32 ok = memcmp(updated.acc.v, fresh.acc.v, sizeof(fresh.acc.v)) == 0;
    if(!ok){
        for(i32 p = 0; p < 2; p++){
            for(i32 i = 0; i < NNUE_HIDDEN; i++){
                if(updated.acc.v[p][i] != fresh.acc.v[p][i]){
                    printf("NNUE accumulator mismatch [%s][%d]: %d != %d\n",
                        p == WHITE ? "WHITE" : "BLACK", i,
                        updated.acc.v[p][i], fresh.acc.v[p][i]);
                    break;
                }
            }
        }
    }
    return ok;
}
#endif
