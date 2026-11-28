#pragma once
#include "types.h"

// Generates training data for the NNUE trainer: plays games from
// random openings with fixed depth searches and writes quiet positions
// as "fen;score" lines, scores in centipawns for the side to move
void run_datagen(u64 target_positions, i32 depth, u32 seed, const char* outpath);
