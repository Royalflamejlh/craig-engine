#!/usr/bin/env python3
"""Play two UCI engines against each other with a live ascii board.

Usage: python3 watch_match.py <white_engine> <black_engine> [clock_seconds]
"""
import os
import sys
import chess
import chess.engine

RESET = "\x1b[0m"
BOLD = "\x1b[1m"


def print_board(board, last_move, tag):
    print(f"\n{BOLD}{tag}{RESET}")
    print("  +-----------------+")
    for rank in range(7, -1, -1):
        row = []
        for file in range(8):
            sq = chess.square(file, rank)
            piece = board.piece_at(sq)
            ch = piece.symbol() if piece else "."
            if last_move and sq in (last_move.from_square, last_move.to_square):
                ch = f"{BOLD}{ch}{RESET}"
            row.append(ch)
        print(f"{rank + 1} | " + " ".join(row) + " |")
    print("  +-----------------+")
    print("    a b c d e f g h")


def main():
    if len(sys.argv) < 3:
        print(__doc__.strip())
        sys.exit(1)

    clock = float(sys.argv[3]) if len(sys.argv) > 3 else 8.0
    paths = [os.path.abspath(p) for p in (sys.argv[1], sys.argv[2])]
    names = [p.rsplit("/", 1)[-1] for p in paths]

    engines = [chess.engine.SimpleEngine.popen_uci(p) for p in paths]
    limit = chess.engine.Limit(
        white_clock=clock, black_clock=clock,
        white_inc=clock / 100, black_inc=clock / 100,
    )

    board = chess.Board()
    print(f"{names[0]} (white) vs {names[1]} (black), {clock:g}s clock per move request")
    try:
        while not board.is_game_over(claim_draw=True):
            idx = 0 if board.turn == chess.WHITE else 1
            result = engines[idx].play(board, limit, info=chess.engine.INFO_SCORE)
            san = board.san(result.move)
            score = result.info.get("score")
            score_str = f"  eval {score.pov(board.turn)}" if score else ""
            board.push(result.move)
            move_no = (board.ply() + 1) // 2
            print_board(board, result.move, f"{move_no}. {names[idx]}: {san}{score_str}")
        print(f"\nResult: {board.result(claim_draw=True)}  ({board.outcome(claim_draw=True).termination.name})")
    finally:
        for engine in engines:
            try:
                engine.quit()
            except chess.engine.EngineError:
                pass


if __name__ == "__main__":
    main()
