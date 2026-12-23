#pragma once
#include "types.h"

// Generates training data for the NNUE trainer: plays games from random
// openings with fixed depth searches and writes a line per position, see
// write_entry. Scores are in the units of the active evaluation, 1000 per
// pawn for the classical one. Only positions with a quiet best move count
// towards the target. A deep run also writes how the answer changed with
// depth and a score for every legal move
void run_datagen(u64 target_positions, i32 depth, u32 seed, const char* outpath, u8 deep);
