#pragma once
#include "types.h"

// Generates training data for the NNUE trainer: plays games from
// random openings with fixed depth searches and writes quiet positions
// as "fen;score" lines. Scores are for the side to move, in the units of
// the active evaluation: 1000 per pawn for the classical one
void run_datagen(u64 target_positions, i32 depth, u32 seed, const char* outpath);
