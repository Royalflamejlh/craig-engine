#pragma once
#include "../types.h"

/*
 * NNUE evaluation: a (768 -> NNUE_HIDDEN)x2 perspective network.
 *
 * Inputs per perspective are (piece type, square) pairs, 12 * 64 = 768.
 * For the black perspective piece colors are swapped and squares are
 * flipped vertically, so one set of first layer weights serves both.
 * The output layer sees the side-to-move accumulator first, then the
 * opponent accumulator, and produces a centipawn score for the side
 * to move.
 */

#define NNUE_INPUT 768

// Quantization: first layer is scaled by NNUE_QA, output weights by
// NNUE_QB, the output bias by both. NNUE_SCALE converts to centipawns.
#define NNUE_QA    255
#define NNUE_QB    64
#define NNUE_SCALE 400

// Network file layout (little endian):
//   u32 magic "CRNN", u32 version, u32 input count, u32 hidden count
//   i16 l1_weights[NNUE_INPUT][hidden]   (feature major)
//   i16 l1_biases[hidden]
//   i16 l2_weights[2 * hidden]           (side to move half first)
//   i32 l2_bias
#define NNUE_MAGIC   0x4E4E5243u // "CRNN"
#define NNUE_VERSION 1u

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

#ifdef DEBUG
// Compares the incrementally updated accumulator against a fresh
// rebuild, returns TRUE when they match
b32 nnue_verify(Position* pos);
#endif
