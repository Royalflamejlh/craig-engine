#include <stdlib.h>
#include "tree.h"
#include "types.h"
#include "tables.h"
#include "params.h"
#include "util.h"

/*
* Killer Moves
*/

void storeKillerMove(KillerMoves* km, int ply, Move move){
   if(GET_FLAGS(move) & (CAPTURE | PROMOTION)) return; // Killer moves are quiet
   for(int i = 0; i < KMV_CNT; i++){
      if(km->table[ply][i] == move) return;
   }
   km->table[ply][km->kmvIdx] = move;
   km->kmvIdx = (km->kmvIdx + 1) % KMV_CNT;
}

u8 isKillerMove(KillerMoves* km, Move move, int ply){ // TODO: Just get all three killer moves and on each move iteration check if they match
   for(int i = 0; i < KMV_CNT; i++){
      if(move == km->table[ply][i]) return TRUE;
   }
   return FALSE;
}


/*
* History Table
*/

// Gravity update: the closer an entry is to the bound the less it moves
// towards it, so scores stay within +-HISTORY_MAX and old results fade
static inline void updateHistory(i16* entry, i32 bonus){
   *entry += bonus - *entry * abs(bonus) / HISTORY_MAX;
}

/*
* Rewards the quiet move that caused a beta cutoff and penalizes the quiet
* moves searched before it at the same node
*/
void storeHistoryMove(HistoryTable* history, u8 pos_flags, Move move, i32 depth, const Move* searched, u32 searched_cnt){
   if(GET_FLAGS(move) & (CAPTURE | PROMOTION)) return;
   i16 (*side)[BOARD_SIZE] = history->table[pos_flags & TURN_MASK];
   i32 bonus = MIN(HISTORY_BONUS * depth * depth, HISTORY_BONUS_MAX);
   updateHistory(&side[GET_FROM(move)][GET_TO(move)], bonus);
   for(u32 i = 0; i < searched_cnt; i++){
      updateHistory(&side[GET_FROM(searched[i])][GET_TO(searched[i])], -bonus);
   }
}
