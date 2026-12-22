#pragma once
#include "types.h"

// Generates training data for the NNUE trainer: plays games from
// random openings with fixed depth searches and writes quiet positions
// as "fen;score;result" lines. Both are for the side to move: the score in
// the units of the active evaluation, 1000 per pawn for the classical one,
// the result as 1 (won), 0 or -1. Games without a result leave it out
void run_datagen(u64 target_positions, i32 depth, u32 seed, const char* outpath);
