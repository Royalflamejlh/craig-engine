#!/usr/bin/env python3
"""Prints what each piece is worth to an engine's static evaluation.

Takes random positions, removes one Black piece at a time and reports by how
much the `eval` command moves in White's favour. Run it on every new network
before a match: a healthy one is near the classical 1000 / 3500 / 3600 / 5000 /
10000. Exits with status 1 unless a knight and a bishop are worth at least two
pawns, a rook more than either and a queen more than a rook.

Examples:
  python3 trainer/material_table.py src/craig.engine
  python3 trainer/material_table.py src/craig.engine --net data/pilot.nnue
  python3 trainer/material_table.py src/craig.engine --classical
"""
import argparse
import os
import random
import re
import subprocess
import sys
import tempfile

import chess

PIECES = [chess.PAWN, chess.KNIGHT, chess.BISHOP, chess.ROOK, chess.QUEEN]


def random_position(rng):
    """A position after 8 to 60 random moves that is not over."""
    while True:
        board = chess.Board()
        for _ in range(rng.randint(8, 60)):
            moves = list(board.legal_moves)
            if not moves:
                break
            board.push(rng.choice(moves))
        if board.legal_moves and not board.is_insufficient_material():
            return board


def without_piece(board, piece, rng):
    """The position without one Black piece of this type, None if impossible."""
    squares = list(board.pieces(piece, chess.BLACK))
    rng.shuffle(squares)
    for square in squares:
        changed = board.copy(stack=False)
        changed.remove_piece_at(square)
        # Removing a blocker must not expose the king of the side to move,
        # nor leave the other one in check
        if changed.is_valid() and changed.is_check() == board.is_check():
            return changed
    return None


def evaluate(args, boards):
    """Static evals from White's side, all positions sent in one go."""
    lines = []
    if args.net:
        lines.append(f"setoption name EvalFile value {os.path.abspath(args.net)}")
    if args.classical:
        lines.append("setoption name UseNNUE value false")
    for board in boards:
        lines += [f"position fen {board.fen()}", "eval"]
    lines.append("quit")
    # Run where no craig.nnue can replace the network under test
    with tempfile.TemporaryDirectory() as cwd:
        result = subprocess.run([os.path.abspath(args.engine)], cwd=cwd, text=True,
                                input="\n".join(lines) + "\n", stdout=subprocess.PIPE)
    if args.net and f"network loaded from {os.path.abspath(args.net)}" not in result.stdout:
        sys.exit(f"the engine did not load {args.net}:\n" + "\n".join(
            line for line in result.stdout.splitlines() if "NNUE" in line))
    evals = [int(x) for x in re.findall(r"info string eval (-?\d+)", result.stdout)]
    if len(evals) != len(boards):
        sys.exit(f"sent {len(boards)} positions but got {len(evals)} evals")
    return [e if b.turn == chess.WHITE else -e for e, b in zip(evals, boards)]


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("engine")
    parser.add_argument("--net", help="network file to load instead of the embedded one")
    parser.add_argument("--classical", action="store_true", help="switch the network off")
    parser.add_argument("--positions", type=int, default=150)
    parser.add_argument("--seed", type=int, default=1)
    args = parser.parse_args()

    rng = random.Random(args.seed)
    boards, removed = [], []  # removed: (index of the full position, piece, index without it)
    for _ in range(args.positions):
        board = random_position(rng)
        full = len(boards)
        boards.append(board)
        for piece in PIECES:
            changed = without_piece(board, piece, rng)
            if changed:
                removed.append((full, piece, len(boards)))
                boards.append(changed)

    evals = evaluate(args, boards)
    print(f"{'piece':<8}{'count':>6}{'median':>8}{'25%':>8}{'75%':>8}{'in pawns':>10}{'wrong sign':>12}")
    medians = {}
    for piece in PIECES:
        change = sorted(evals[b] - evals[a] for a, p, b in removed if p == piece)
        if not change:
            sys.exit(f"no position with a removable {chess.piece_name(piece)}, use more --positions")
        n = len(change)
        medians[piece] = change[n // 2]
        in_pawns = medians[piece] / medians[chess.PAWN] if medians[chess.PAWN] else float("nan")
        print(f"{chess.piece_name(piece):<8}{n:>6}{medians[piece]:>8}{change[n // 4]:>8}"
              f"{change[3 * n // 4]:>8}{in_pawns:>10.2f}{sum(c <= 0 for c in change) / n:>12.0%}")

    pawn, knight, bishop, rook, queen = (medians[p] for p in PIECES)
    if not (pawn > 0 and min(knight, bishop) >= 2 * pawn and max(knight, bishop) < rook < queen):
        print("BAD: expected knight and bishop >= 2 pawns, both < rook < queen")
        sys.exit(1)
    print("OK: the piece values are plausible")


if __name__ == "__main__":
    main()
