#pragma once
#include "types.h"

void storeKillerMove(KillerMoves* km, i32 ply, Move move);
u8 isKillerMove(KillerMoves* km, Move move, int ply);
void clearKillerMoves(KillerMoves* km);

void storeHistoryMove(HistoryTable* history, u8 pos_flags, Move move, i32 depth, const Move* searched, u32 searched_cnt);

/*
* History score of a quiet move, 0 for captures and promotions
*/
static inline i32 getHistoryScore(const HistoryTable* history, u8 pos_flags, Move move){
   if(GET_FLAGS(move) & (CAPTURE | PROMOTION)) return 0;
   return history->table[pos_flags & TURN_MASK][GET_FROM(move)][GET_TO(move)];
}

