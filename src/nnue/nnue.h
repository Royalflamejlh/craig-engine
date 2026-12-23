#pragma once
#include "../types.h"

/*
 * NNUE evaluation: a (768 -> NNUE_HIDDEN)x2 perspective network.
 *
 * Inputs per perspective are (piece type, square) pairs, 12 * 64 = 768.
 * For the black perspective piece colors are swapped and squares are
 * flipped vertically, so one set of first layer weights serves both.
 * The output layer sees the side-to-move accumulator first, then the
 * opponent accumulator, and produces a score for the side to move.
 *
 * What else a network has is up to its file:
 *   mirroring       the board is flipped sideways to keep the own king on
 *                   files a to d
 *   king areas      own first layer weights for groups of king squares
 *   SCReLU          the clipped activations are squared
 *   output buckets  own output weights by the number of pieces left
 *   heads           more outputs than the score, see NnueHead
 *   policy          an output per piece type and target square, for ordering
 */

#define NNUE_INPUT 768

// Quantization: first layer is scaled by NNUE_QA, output weights by
// NNUE_QB, the output bias by both. NNUE_SCALE converts to the units of
// the labels, a file can bring its own.
#define NNUE_QA    255
#define NNUE_QB    64
#define NNUE_QA_SMALL 127 // Instead of NNUE_QA in networks with 8 bit weights
#define NNUE_SCALE 400

#define NNUE_MAX_AREAS   16
#define NNUE_MAX_BUCKETS 8
#define NNUE_POLICY      (6 * 64) // Piece type and target square, as the side to move sees them

typedef enum {
    NNUE_SCORE,       // Always there
    NNUE_UNCERTAINTY, // How far off the score is expected to be, in the same units
    NNUE_UNSETTLED,   // Chance that a deeper search finds another answer, 0 to 1000
    NNUE_BREADTH,     // Number of moves close to the best one, times 100
    NNUE_HEADS
} NnueHead;

// Network file layout (little endian):
//   u32 magic "CRNN", u32 version, u32 input count, u32 hidden count
//   i16 l1_weights[NNUE_INPUT][hidden]   (feature major)
//   i16 l1_biases[hidden]
//   i16 l2_weights[2 * hidden]           (side to move half first)
//   i32 l2_bias
// Version 2 adds after the hidden count
//   u32 flags, u32 king areas, u32 output buckets, u32 heads,
//   u32 scale (instead of NNUE_SCALE)
//   u8  king area of each square, from the own side (64 bytes)
// then has l1_weights for every king area, l1_biases, and
//   i16 l2_weights[heads][buckets][2 * hidden], i32 l2_bias[heads][buckets]
//   i16 policy[NNUE_POLICY][2 * hidden], i32 policy_bias[NNUE_POLICY]
//       only with the policy flag
#define NNUE_MAGIC   0x4E4E5243u // "CRNN"
#define NNUE_VERSION 1u
#define NNUE_VERSION_2 2u
#define NNUE_HEADER_2 100 // Bytes before the weights
#define NNUE_FLAG_SCRELU 1u
#define NNUE_FLAG_MIRROR 2u
#define NNUE_FLAG_POLICY 4u
#define NNUE_FLAG_SMALL  8u // l1_weights, l2_weights and policy are i8, scaled for NNUE_QA_SMALL

// Loaded at startup from the working directory when present,
// overriding the embedded network
#define NNUE_DEFAULT_FILE "craig.nnue"

// Nonzero once a network has been loaded; evaluation and the
// accumulator bookkeeping in make/unmake are all gated on this
extern b32 nnue_active;

b32  nnue_load(const char* path);
b32  nnue_load_embedded(void);
b32  nnue_weights_loaded(void);

void nnue_refresh(Position* pos);
void nnue_make_move(Position* pos, Move move);
void nnue_unmake_move(Position* pos, Move move, char captured, i32 mover_turn);
i32  nnue_evaluate(Position* pos); // Brings the accumulator up to date first


// Output of an extra head, 0 when the network does not have it
b32  nnue_has_head(NnueHead head);
i32  nnue_head(Position* pos, NnueHead head);

// Policy scores of a move list, larger is better. FALSE without a policy layer
b32  nnue_has_policy(void);
void nnue_policy(Position* pos, const Move* moves, i32* scores, u32 count);

#ifdef DEBUG
// Compares the incrementally updated accumulator against a fresh
// rebuild, returns TRUE when they match
b32 nnue_verify(Position* pos);
#endif
