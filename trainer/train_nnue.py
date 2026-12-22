#!/usr/bin/env python3
"""NNUE trainer for the Craig engine.

The network is a (768 -> HIDDEN)x2 perspective net matching src/nnue:
768 (piece, square) inputs per perspective, shared first layer weights,
clipped ReLU, and a single output neuron over both accumulators with
the side to move first. Trained in float32 with numpy, exported with
the quantization scheme the engine expects (QA=255, QB=64, SCALE=400).

The network outputs the units of its labels. Classical datagen labels have
1000 per pawn, and so do the exchange values and margins in src/params.h:
keep every network at that scale. SCALE is only the fixed point factor
between the last layer and the output, it says nothing about pawns.

Commands:
  train       train a network from datagen "fen;score" or "fen;score;result" files
  random-net  write a tiny random network (pipeline testing only)
  rescale     multiply a network's output by a factor
  check       print the quantized eval of a FEN, mirrors the C engine
  embed       generate src/nnue/nnue_net.c from a network file

Examples:
  python3 trainer/train_nnue.py train --data data/*.txt --out craig.nnue
  python3 trainer/train_nnue.py check --net craig.nnue --fen "startpos"
  python3 trainer/train_nnue.py embed --net craig.nnue --out src/nnue/nnue_net.c
"""
import argparse
import glob
import os
import re
import struct
import sys
from array import array

import numpy as np

INPUT = 768
QA = 255
QB = 64
SCALE = 400
WDL_SCALE = 2600    # fits datagen results against scores at 1000 per pawn
MAGIC = 0x4E4E5243  # "CRNN"
VERSION = 1
MAX_FEATURES = 32   # 32 pieces at most
PAD = INPUT         # padding index, mapped to an always-zero weight row
WEIGHT_CLIP = 1.98  # keeps quantized accumulators well inside i16

PIECE_INDEX = {c: i for i, c in enumerate("PNBRQKpnbrqk")}
START_FEN = "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1"
TYPES_H = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "src", "types.h")

# Maps a feature to the same piece seen from the other perspective, so only
# the side to move's features have to be stored
FLIP = np.array([(f // 64 + 6) % 12 * 64 + (f % 64 ^ 56) for f in range(INPUT)] + [PAD],
                dtype=np.uint16)


def engine_hidden():
    """The hidden size the engine is built with, NNUE_HIDDEN in src/types.h."""
    with open(TYPES_H) as f:
        match = re.search(r"^#define NNUE_HIDDEN (\d+)", f.read(), re.M)
    if not match:
        sys.exit(f"no NNUE_HIDDEN definition found in {TYPES_H}")
    return int(match.group(1))


def warn_hidden(hidden):
    if hidden != engine_hidden():
        print(f"warning: hidden size {hidden}, but src/types.h has NNUE_HIDDEN "
              f"{engine_hidden()}: the engine will reject this network", file=sys.stderr)


def fen_features(fen):
    """Returns (white_persp, black_persp, white_to_move) feature lists."""
    fields = fen.split()
    board, stm = fields[0], fields[1]
    white, black = [], []
    square = 56  # a8
    for ch in board:
        if ch == "/":
            square -= 16
        elif ch.isdigit():
            square += int(ch)
        else:
            piece = PIECE_INDEX[ch]
            flipped = piece - 6 if piece >= 6 else piece + 6
            white.append(piece * 64 + square)
            black.append(flipped * 64 + (square ^ 56))
            square += 1
    return white, black, stm == "w"


def load_dataset(paths, cache):
    """Returns (features, scores, shard sizes), 68 bytes per position."""
    source = [f"{os.path.basename(p)}:{os.path.getsize(p)}" for p in paths]
    if cache and os.path.exists(cache):
        data = np.load(cache)
        if "source" in data and data["source"].tolist() == source:
            return data["us"], data["score"], data["shards"]
        print(f"{cache} was built from other data files, rebuilding it")

    # Typed arrays: lists of Python ints need over ten times the memory
    us, score = array("H"), array("f")
    shards = []
    skipped = 0
    for path in paths:
        before = len(score)
        with open(path) as f:
            for line in f:
                try:
                    # Newer files have the game result as a third field, not used yet
                    fen, cp = line.strip().split(";")[:2]
                    white, black, wtm = fen_features(fen)
                    cp = int(cp)
                except (IndexError, KeyError, ValueError):
                    skipped += 1  # truncated or malformed line
                    continue
                row = white if wtm else black
                us.extend(row + [PAD] * (MAX_FEATURES - len(row)))
                score.append(cp)
        shards.append(len(score) - before)
        print(f"loaded {path}: {len(score)} total positions", flush=True)
    if skipped:
        print(f"skipped {skipped} malformed lines")

    us = np.frombuffer(us, dtype=np.uint16).reshape(-1, MAX_FEATURES)
    score = np.frombuffer(score, dtype=np.float32)
    if cache:
        with open(cache, "wb") as f:
            np.savez(f, us=us, score=score, shards=shards, source=source)
        print(f"cached dataset to {cache}")
    return us, score, shards


def split_validation(shards):
    """Holds out the end of every shard. Neighbouring lines come from the
    same game, a random split would put near copies in both halves."""
    fraction = min(0.1, max(0.01, 1024 / max(1, sum(shards))))
    train_rows, val_rows = [], []
    start = 0
    for size in shards:
        cut = start + size - int(np.ceil(size * fraction))
        train_rows.append(np.arange(start, cut))
        val_rows.append(np.arange(cut, start + size))
        start += size
    return np.concatenate(train_rows), np.concatenate(val_rows)


def sigmoid(x):
    return 1.0 / (1.0 + np.exp(-x))


def batch_matrix(idx_batch, buf):
    """Scatters feature indices into a dense (B, INPUT+1) 0/1 matrix."""
    buf.fill(0.0)
    rows = np.repeat(np.arange(idx_batch.shape[0]), idx_batch.shape[1])
    buf[rows, idx_batch.ravel()] = 1.0
    buf[:, PAD] = 0.0
    return buf


class Adam:
    def __init__(self, shape, lr):
        self.m = np.zeros(shape, dtype=np.float32)
        self.v = np.zeros(shape, dtype=np.float32)
        self.lr = lr
        self.t = 0

    def step(self, param, grad):
        b1, b2, eps = 0.9, 0.999, 1e-8
        self.t += 1
        self.m = b1 * self.m + (1 - b1) * grad
        self.v = b2 * self.v + (1 - b2) * grad * grad
        m_hat = self.m / (1 - b1 ** self.t)
        v_hat = self.v / (1 - b2 ** self.t)
        param -= self.lr * m_hat / (np.sqrt(v_hat) + eps)


def train(args):
    paths = []
    for pattern in args.data:
        paths.extend(sorted(glob.glob(pattern)))
    if not paths:
        sys.exit("no data files matched")
    us, score, shards = load_dataset(paths, args.cache)
    train_rows, val_rows = split_validation(shards)
    n = len(train_rows)
    print(f"dataset: {n} training and {len(val_rows)} validation positions, "
          f"hidden size {args.hidden}")
    if n < args.batch:
        sys.exit(f"fewer training positions than one batch ({args.batch}), lower --batch")
    warn_hidden(args.hidden)

    rng = np.random.default_rng(42)
    hidden = args.hidden
    if args.init:
        # Warm start from an exported network (loses only quantization noise)
        l1w, l1b, l2w, l2b, net_hidden = read_net(args.init)
        assert net_hidden == hidden, "--init network has a different hidden size"
        w1 = np.zeros((INPUT + 1, hidden), dtype=np.float32)
        w1[:INPUT] = l1w.astype(np.float32) / QA
        b1 = l1b.astype(np.float32) / QA
        w2 = l2w.astype(np.float32) / QB
        b2 = np.array([l2b / (QA * QB)], dtype=np.float32)
        print(f"warm start from {args.init}")
    else:
        # He-style init on the extended (INPUT+1) matrix, padding row zero
        w1 = (rng.standard_normal((INPUT + 1, hidden)) * np.sqrt(1.0 / 24)).astype(np.float32)
        w1[PAD] = 0.0
        b1 = np.zeros(hidden, dtype=np.float32)
        w2 = (rng.standard_normal(2 * hidden) * np.sqrt(1.0 / hidden)).astype(np.float32)
        b2 = np.zeros(1, dtype=np.float32)

    opt_w1 = Adam(w1.shape, args.lr)
    opt_b1 = Adam(b1.shape, args.lr)
    opt_w2 = Adam(w2.shape, args.lr)
    opt_b2 = Adam(b2.shape, args.lr)

    batch = args.batch
    score = score * np.float32(args.label_scale)
    # "sigmoid" squashes scores to win probability space, "cp" trains on
    # the raw scores which keeps gradients alive for large advantages
    squash = SCALE / args.wdl_scale  # network output to sigmoid argument
    if args.loss == "sigmoid":
        target = sigmoid(score / args.wdl_scale)
    else:
        target = score / SCALE
    xu = np.zeros((batch, INPUT + 1), dtype=np.float32)
    xt = np.zeros((batch, INPUT + 1), dtype=np.float32)

    def forward(mu, mt):
        pre_u = mu @ w1 + b1
        pre_t = mt @ w1 + b1
        h_u = np.clip(pre_u, 0.0, 1.0)
        h_t = np.clip(pre_t, 0.0, 1.0)
        out = h_u @ w2[:hidden] + h_t @ w2[hidden:] + b2[0]
        return pre_u, pre_t, h_u, h_t, out

    optimizers = (opt_w1, opt_b1, opt_w2, opt_b2)
    decay_at = {max(1, int(args.epochs * 0.6)), max(2, int(args.epochs * 0.85))}

    # Everything needed to continue after an interruption, saved every epoch
    checkpoint = args.out + ".ckpt.npz"
    settings = [hidden, args.epochs, batch, args.loss, str(args.lr), n,
                args.wdl_scale, args.label_scale]
    first_epoch = 1
    if args.resume:
        state = np.load(checkpoint)
        if state["settings"].tolist() != [str(x) for x in settings]:
            sys.exit(f"{checkpoint} was written with other settings or data: "
                     f"{state['settings'].tolist()}, now {settings}")
        w1, b1, w2, b2 = (state[k] for k in ("w1", "b1", "w2", "b2"))
        for i, opt in enumerate(optimizers):
            opt.m, opt.v = state[f"m{i}"], state[f"v{i}"]
            opt.t, opt.lr = int(state["t"]), float(state["lr"])
        first_epoch = int(state["epoch"]) + 1
        print(f"resuming at epoch {first_epoch} from {checkpoint}")

    for epoch in range(first_epoch, args.epochs + 1):
        if epoch in decay_at:
            for opt in optimizers:
                opt.lr *= 0.3
            print(f"learning rate decayed to {opt_w1.lr:.2e}")
        # Seeded per epoch so a resumed run shuffles like an uninterrupted one
        order = np.random.default_rng([42, epoch]).permutation(train_rows)
        losses = []
        for start in range(0, n - batch + 1, batch):
            rows = order[start:start + batch]
            mu = batch_matrix(us[rows], xu)
            mt = batch_matrix(FLIP[us[rows]], xt)
            t = target[rows]

            pre_u, pre_t, h_u, h_t, out = forward(mu, mt)
            if args.loss == "sigmoid":
                p = sigmoid(out * squash)
                losses.append(np.mean((p - t) ** 2))
                dout = (2.0 / batch) * (p - t) * p * (1.0 - p) * squash
            else:
                losses.append(np.mean((out - t) ** 2))
                dout = (2.0 / batch) * (out - t)
            dw2 = np.concatenate([h_u.T @ dout, h_t.T @ dout])
            db2 = dout.sum(keepdims=True)
            dpre_u = np.outer(dout, w2[:hidden]) * ((pre_u > 0) & (pre_u < 1))
            dpre_t = np.outer(dout, w2[hidden:]) * ((pre_t > 0) & (pre_t < 1))
            dw1 = mu.T @ dpre_u + mt.T @ dpre_t
            db1 = dpre_u.sum(axis=0) + dpre_t.sum(axis=0)

            opt_w1.step(w1, dw1.astype(np.float32))
            opt_b1.step(b1, db1.astype(np.float32))
            opt_w2.step(w2, dw2.astype(np.float32))
            opt_b2.step(b2, db2.astype(np.float32))

            np.clip(w1, -WEIGHT_CLIP, WEIGHT_CLIP, out=w1)
            np.clip(w2, -WEIGHT_CLIP, WEIGHT_CLIP, out=w2)
            w1[PAD] = 0.0

        # validation over the held out slice
        val_losses, val_errors = [], []
        for start in range(0, len(val_rows), batch):
            rows = val_rows[start:start + batch]
            mu = batch_matrix(us[rows], xu[:len(rows)])
            mt = batch_matrix(FLIP[us[rows]], xt[:len(rows)])
            out = forward(mu, mt)[4]
            pred = sigmoid(out * squash) if args.loss == "sigmoid" else out
            val_losses.append(np.mean((pred - target[rows]) ** 2))
            val_errors.append(np.mean(np.abs(out * SCALE - score[rows])))
        print(f"epoch {epoch:3d}  train {np.mean(losses):.6f}  val {np.mean(val_losses):.6f}  "
              f"mean error {np.mean(val_errors):.0f}", flush=True)

        export(w1[:INPUT], b1, w2, b2, hidden, args.out)
        moments = {f"m{i}": opt.m for i, opt in enumerate(optimizers)}
        moments.update({f"v{i}": opt.v for i, opt in enumerate(optimizers)})
        with open(checkpoint + ".tmp", "wb") as f:
            np.savez(f, settings=[str(x) for x in settings], epoch=epoch, t=opt_w1.t,
                     lr=opt_w1.lr, w1=w1, b1=b1, w2=w2, b2=b2, **moments)
        os.replace(checkpoint + ".tmp", checkpoint)


def export(w1, b1, w2, b2, hidden, path):
    l1w = np.clip(np.round(w1 * QA), -32768, 32767).astype("<i2")
    l1b = np.clip(np.round(b1 * QA), -32768, 32767).astype("<i2")
    l2w = np.clip(np.round(w2 * QB), -32768, 32767).astype("<i2")
    l2b = int(np.round(b2[0] * QA * QB))
    with open(path, "wb") as f:
        f.write(struct.pack("<4I", MAGIC, VERSION, INPUT, hidden))
        f.write(l1w.tobytes())
        f.write(l1b.tobytes())
        f.write(l2w.tobytes())
        f.write(struct.pack("<i", l2b))
    print(f"exported network to {path}")


def read_net(path):
    with open(path, "rb") as f:
        header = f.read(16)
        if len(header) < 16 or struct.unpack("<3I", header[:12]) != (MAGIC, VERSION, INPUT):
            sys.exit(f"{path} is not a compatible network file")
        hidden = struct.unpack("<I", header[12:])[0]
        expected = 16 + 2 * hidden * (INPUT + 3) + 4
        if os.path.getsize(path) != expected:
            sys.exit(f"{path} has {os.path.getsize(path)} bytes, expected {expected}")
        l1w = np.frombuffer(f.read(INPUT * hidden * 2), dtype="<i2").reshape(INPUT, hidden)
        l1b = np.frombuffer(f.read(hidden * 2), dtype="<i2")
        l2w = np.frombuffer(f.read(2 * hidden * 2), dtype="<i2")
        l2b = struct.unpack("<i", f.read(4))[0]
    return l1w.astype(np.int32), l1b.astype(np.int32), l2w.astype(np.int32), l2b, hidden


def rescale(args):
    """Scales the last layer, for example to test the search margins with
    the same network at another pawn value."""
    l1w, l1b, l2w, l2b, hidden = read_net(args.net)
    export(l1w / QA, l1b / QA, l2w / QB * args.factor,
           np.array([l2b / (QA * QB) * args.factor]), hidden, args.out)


def check(args):
    """Quantized eval of a FEN with the same integer math as the engine."""
    l1w, l1b, l2w, l2b, hidden = read_net(args.net)
    warn_hidden(hidden)
    fen = START_FEN if args.fen == "startpos" else args.fen
    white, black, wtm = fen_features(fen)
    acc_w = l1b + l1w[white].sum(axis=0)
    acc_b = l1b + l1w[black].sum(axis=0)
    acc_us, acc_them = (acc_w, acc_b) if wtm else (acc_b, acc_w)
    total = int(np.clip(acc_us, 0, QA) @ l2w[:hidden])
    total += int(np.clip(acc_them, 0, QA) @ l2w[hidden:])
    total += l2b
    eval_cp = abs(total) * SCALE // (QA * QB)  # C division truncates
    if total < 0:
        eval_cp = -eval_cp
    print(eval_cp)


def random_net(args):
    rng = np.random.default_rng(args.seed)
    hidden = args.hidden
    w1 = rng.uniform(-0.05, 0.05, (INPUT, hidden)).astype(np.float32)
    b1 = rng.uniform(-0.02, 0.02, hidden).astype(np.float32)
    w2 = rng.uniform(-0.5, 0.5, 2 * hidden).astype(np.float32)
    b2 = np.zeros(1, dtype=np.float32)
    export(w1, b1, w2, b2, hidden, args.out)


def embed(args):
    hidden = read_net(args.net)[4]
    if hidden != engine_hidden():
        sys.exit(f"{args.net} has hidden size {hidden}, but src/types.h has NNUE_HIDDEN "
                 f"{engine_hidden()}: change it first, or the engine would reject the network")
    with open(args.net, "rb") as f:
        blob = f.read()
    lines = [
        "/*",
        " * Default NNUE network compiled into the binary.",
        " *",
        " * Generated by trainer/train_nnue.py embed, do not edit by hand.",
        f" * Source network: {os.path.basename(args.net)} ({len(blob)} bytes)",
        " */",
        "",
        "const unsigned char nnue_embedded_net[] = {",
    ]
    for i in range(0, len(blob), 16):
        chunk = ",".join(str(b) for b in blob[i:i + 16])
        lines.append(f"    {chunk},")
    lines.append("};")
    lines.append(f"const unsigned int nnue_embedded_net_size = {len(blob)};")
    lines.append("")
    with open(args.out, "w") as f:
        f.write("\n".join(lines))
    print(f"embedded {len(blob)} bytes into {args.out}")


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("train")
    p.add_argument("--data", nargs="+", required=True, help="datagen output files or globs")
    p.add_argument("--out", default="craig.nnue")
    p.add_argument("--cache", default=None, help="npz cache for the parsed dataset, rebuilt when the data files change")
    p.add_argument("--hidden", type=int, default=engine_hidden(),
                   help="default: NNUE_HIDDEN in src/types.h")
    p.add_argument("--epochs", type=int, default=40)
    p.add_argument("--batch", type=int, default=16384)
    p.add_argument("--lr", type=float, default=1e-3)
    p.add_argument("--loss", choices=["sigmoid", "cp"], default="cp")
    p.add_argument("--wdl-scale", type=float, default=WDL_SCALE,
                   help="score that --loss sigmoid maps to a 73%% expected result")
    p.add_argument("--label-scale", type=float, default=1.0,
                   help="factor on every score, to bring labels to 1000 per pawn "
                        "(datagen prints the pawn value of its labels)")
    p.add_argument("--init", default=None, help="warm start from an exported .nnue")
    p.add_argument("--resume", action="store_true",
                   help="continue an interrupted run from <out>.ckpt.npz")
    p.set_defaults(func=train)

    p = sub.add_parser("random-net")
    p.add_argument("--out", required=True)
    p.add_argument("--hidden", type=int, default=engine_hidden(),
                   help="default: NNUE_HIDDEN in src/types.h")
    p.add_argument("--seed", type=int, default=1234)
    p.set_defaults(func=random_net)

    p = sub.add_parser("rescale")
    p.add_argument("--net", required=True)
    p.add_argument("--factor", type=float, required=True)
    p.add_argument("--out", required=True)
    p.set_defaults(func=rescale)

    p = sub.add_parser("check")
    p.add_argument("--net", required=True)
    p.add_argument("--fen", required=True)
    p.set_defaults(func=check)

    p = sub.add_parser("embed")
    p.add_argument("--net", required=True)
    p.add_argument("--out", required=True)
    p.set_defaults(func=embed)

    args = parser.parse_args()
    args.func(args)


if __name__ == "__main__":
    main()
