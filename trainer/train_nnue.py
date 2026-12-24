#!/usr/bin/env python3
"""NNUE trainer for the Craig engine.

The network is a (768 -> HIDDEN)x2 perspective net matching src/nnue:
768 (piece, square) inputs per perspective, shared first layer weights,
clipped ReLU, and an output neuron over both accumulators with the side
to move first. Mirroring, king areas, squared activations and output
buckets are options of train and are stored in the network file. Trained
in float32 with numpy, exported with the quantization scheme the engine
expects (QA=255, QB=64, SCALE=400).

The network outputs the units of its labels. Classical datagen labels have
1000 per pawn, and so do the exchange values and margins in src/params.h:
keep every network at that scale. SCALE is only the fixed point factor
between the last layer and the output, it says nothing about pawns.

Commands:
  train       train a network from datagen files
  outputs     add uncertainty, unsettled and breadth outputs to a network
  policy      add a policy layer for move ordering to a network
  random-net  write a tiny random network (pipeline testing only)
  rescale     multiply a network's output by a factor
  shrink      convert a network to 8 bit weights
  widen       double the neurons without changing the output (speed tests)
  check       print the quantized eval of a FEN, mirrors the C engine
  embed       generate src/nnue/nnue_net.c from a network file

Examples:
  python3 trainer/train_nnue.py train --data data/*.txt --out craig.nnue
  python3 trainer/train_nnue.py check --net craig.nnue --fen "startpos"
  python3 trainer/train_nnue.py embed --net craig.nnue --out src/nnue/nnue_net.c
"""
import argparse
import glob
import multiprocessing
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
VERSION_2 = 2       # with the options below, see src/nnue/nnue.h
FLAG_SCRELU, FLAG_MIRROR, FLAG_POLICY, FLAG_SMALL = 1, 2, 4, 8
QA_SMALL = 127      # instead of QA in networks with 8 bit weights
POLICY = 6 * 64
UNKNOWN = 2         # result of a game that was cut off
MAX_FEATURES = 32   # 32 pieces at most
PAD = INPUT         # padding index, mapped to an always-zero weight row
WEIGHT_CLIP = 1.98  # keeps quantized accumulators well inside i16

PIECE_INDEX = {c: i for i, c in enumerate("PNBRQKpnbrqk")}
START_FEN = "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1"

# King square groups with their own first layer weights, from the own side
# (a1 first). They are used with mirroring, so files e to h only repeat a to d
KING_AREAS = {
    1: ["00000000"] * 8,
    4: ["00111100"] + ["22222222"] + ["33333333"] * 6,
    8: ["01233210", "45544554", "66666666", "66666666"] + ["77777777"] * 4,
}
TYPES_H = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "src", "types.h")

# Maps a feature to its mirror image, with files a to h swapped
MIRROR = np.array([f ^ 7 for f in range(INPUT)] + [PAD], dtype=np.uint16)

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


def parse_file(path):
    """Reads a datagen file: fen;score[;result[;kind;best move[;...]]]."""
    # Typed arrays: lists of Python ints need over ten times the memory
    us, score = array("H"), array("f")
    result, quiet, policy = array("b"), array("b"), array("H")
    skipped = 0
    with open(path) as f:
        for line in f:
            try:
                fields = line.rstrip("\n").split(";")
                white, black, wtm = fen_features(fields[0])
                cp = int(fields[1])
                res = int(fields[2]) if len(fields) > 2 and fields[2] else UNKNOWN
                kind, best = fields[3:5] if len(fields) > 4 else ("q", None)
                row = white if wtm else black
                index = POLICY
                if best:
                    turn = 0 if wtm else 56
                    source = (ord(best[0]) - 97 + (ord(best[1]) - 49) * 8) ^ turn
                    target = (ord(best[2]) - 97 + (ord(best[3]) - 49) * 8) ^ turn
                    index = next(f for f in row if f < 384 and f % 64 == source) // 64 * 64 + target
            except (IndexError, KeyError, ValueError, StopIteration):
                skipped += 1  # truncated or malformed line
                continue
            us.extend(row + [PAD] * (MAX_FEATURES - len(row)))
            score.append(cp)
            result.append(res)
            quiet.append(kind == "q")
            policy.append(index)
    print(f"loaded {path}: {len(score)} positions"
          + (f", skipped {skipped} malformed lines" if skipped else ""), flush=True)
    return (np.frombuffer(us, dtype=np.uint16).reshape(-1, MAX_FEATURES),
            np.frombuffer(score, dtype=np.float32), np.frombuffer(result, dtype=np.int8),
            np.frombuffer(quiet, dtype=np.int8), np.frombuffer(policy, dtype=np.uint16))


FIELDS = ["us", "score", "result", "quiet", "policy"]


def load_dataset(paths, cache, jobs=4):
    """Returns a dict of the columns in FIELDS and "shards", the file sizes in
    positions. 72 bytes per position."""
    source = [f"{os.path.basename(p)}:{os.path.getsize(p)}" for p in paths]
    if cache and os.path.exists(cache):
        data = np.load(cache)
        if data["source"].tolist() == source and all(k in data for k in FIELDS):
            return {k: data[k] for k in FIELDS + ["shards"]}
        print(f"{cache} was built from other data files, rebuilding it")
    with multiprocessing.Pool(min(jobs, len(paths))) as pool:
        parts = pool.map(parse_file, paths, chunksize=1)
    data = {k: np.concatenate([part[i] for part in parts]) for i, k in enumerate(FIELDS)}
    data["shards"] = np.array([len(part[1]) for part in parts])
    if cache:
        with open(cache, "wb") as f:
            np.savez(f, source=source, **data)
        print(f"cached dataset to {cache}")
    return data


def split_validation(shards, fraction=None):
    """Holds out the end of every shard. Neighbouring lines come from the
    same game, a random split would put near copies in both halves."""
    fraction = fraction or min(0.1, max(0.01, 1024 / max(1, sum(shards))))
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


class Inputs:
    """Turns stored positions into first layer inputs for both perspectives."""

    def __init__(self, us, mirror, areas):
        self.us = us
        self.mirror = mirror
        self.areas = np.array([int(c) for row in KING_AREAS[areas] for c in row])
        self.count = areas

    def king_squares(self, features):
        is_king = (features >= 320) & (features < 384)
        return features[np.arange(len(features)), is_king.argmax(axis=1)] - 320

    def dense(self, features):
        """Returns a (B, INPUT) 0/1 matrix and the king area of every row."""
        king = self.king_squares(features).astype(np.int64)
        if self.mirror:
            flip = (king & 7) > 3
            features = np.where(flip[:, None], MIRROR[features], features)
            king = np.where(flip, king ^ 7, king)
        matrix = np.zeros((len(features), INPUT + 1), dtype=np.float32)
        matrix[np.arange(len(features))[:, None], features] = 1.0
        return matrix[:, :INPUT], self.areas[king]

    def batch(self, rows):
        """Both perspectives, and the number of pieces."""
        us = self.us[rows]
        return self.dense(us), self.dense(FLIP[us]), (us != PAD).sum(axis=1)


class Adam:
    def __init__(self, shape, lr):
        self.m = np.zeros(shape, dtype=np.float32)
        self.v = np.zeros(shape, dtype=np.float32)
        self.lr = lr
        self.t = 0

    def step(self, param, grad):
        b1, b2, eps = np.float32(0.9), np.float32(0.999), np.float32(1e-8)
        self.t += 1
        self.m *= b1
        self.m += (1 - b1) * grad
        self.v *= b2
        self.v += (1 - b2) * grad * grad
        step = self.lr * np.sqrt(1 - 0.999 ** self.t) / (1 - 0.9 ** self.t)
        param -= np.float32(step) * self.m / (np.sqrt(self.v) + eps)


def buckets_of(pieces, count):
    """Output bucket by the number of pieces, as output_bucket in nnue.c."""
    return (pieces - 1) * count // 32


class Model:
    """The float network and its gradients."""

    def __init__(self, hidden, areas, buckets, mirror, screlu, rng, small=False):
        self.hidden, self.areas, self.buckets = hidden, areas, buckets
        self.mirror, self.screlu, self.small = mirror, screlu, small
        # He-style init, each perspective has at most 32 active inputs
        self.p = {
            "w1": (rng.standard_normal((INPUT, hidden)) * np.sqrt(1.0 / 24)).astype(np.float32),
            "b1": np.zeros(hidden, dtype=np.float32),
            "w2": np.repeat((rng.standard_normal((1, 2 * hidden)) * np.sqrt(1.0 / hidden))
                            .astype(np.float32), buckets, axis=0),
            "b2": np.zeros(buckets, dtype=np.float32),
        }
        if areas > 1:
            # Every area adds its own weights to the shared w1, so squares that
            # an area rarely sees still learn from the others
            self.p["area"] = np.zeros((areas, INPUT, hidden), dtype=np.float32)

    def load(self, net):
        """Warm start from an exported network, loses only quantization noise."""
        if (net["hidden"], net["l1"].shape[0], net["mirror"], net["screlu"]) != (
                self.hidden, self.areas, self.mirror, self.screlu):
            sys.exit("the --init network has another layout")
        qa = QA_SMALL if net["small"] else QA
        self.p["w1"][:] = net["l1"].mean(axis=0) / qa
        if self.areas > 1:
            self.p["area"][:] = net["l1"] / qa - self.p["w1"]
        self.p["b1"][:] = net["l1_bias"] / qa
        self.p["w2"][:] = net["l2"][0] / QB    # one bucket spreads to all of them
        self.p["b2"][:] = net["l2_bias"][0] / (qa * QB)

    def accumulate(self, x):
        matrix, area = x
        pre = matrix @ self.p["w1"] + self.p["b1"]
        if self.areas > 1:
            for a in range(self.areas):
                rows = np.flatnonzero(area == a)
                if len(rows):
                    pre[rows] += matrix[rows] @ self.p["area"][a]
        return pre

    def hidden_layer(self, batch):
        """Activations of both halves next to each other, and the clipped sums."""
        clipped = np.clip(np.concatenate([self.accumulate(batch[0]), self.accumulate(batch[1])],
                                         axis=1), 0.0, 1.0)
        return (clipped * clipped if self.screlu else clipped), clipped

    def forward(self, batch):
        act, clipped = self.hidden_layer(batch)
        bucket = buckets_of(batch[2], self.buckets)
        out = (act @ self.p["w2"].T)[np.arange(len(bucket)), bucket] + self.p["b2"][bucket]
        return out, (act, clipped, bucket)

    def backward(self, batch, state, dout):
        act, clipped, bucket = state
        d = np.zeros((len(dout), self.buckets), dtype=np.float32)
        d[np.arange(len(dout)), bucket] = dout
        grads = {"w2": d.T @ act, "b2": d.sum(axis=0)}
        dpre = (d @ self.p["w2"]) * ((clipped > 0) & (clipped < 1))
        if self.screlu:
            dpre *= 2 * clipped
        us, them = dpre[:, :self.hidden], dpre[:, self.hidden:]
        grads["w1"] = batch[0][0].T @ us + batch[1][0].T @ them
        grads["b1"] = dpre[:, :self.hidden].sum(axis=0) + dpre[:, self.hidden:].sum(axis=0)
        if self.areas > 1:
            grads["area"] = np.zeros_like(self.p["area"])
            for (matrix, area), part in ((batch[0], us), (batch[1], them)):
                for a in range(self.areas):
                    rows = np.flatnonzero(area == a)
                    if len(rows):
                        grads["area"][a] += matrix[rows].T @ part[rows]
        return grads

    def clip(self):
        # 127 stands for 1 in the first layer of a network with 8 bit weights
        limit = 1.0 if self.small else WEIGHT_CLIP
        np.clip(self.p["w1"], -limit, limit, out=self.p["w1"])
        np.clip(self.p["w2"], -WEIGHT_CLIP, WEIGHT_CLIP, out=self.p["w2"])
        if self.areas > 1:
            np.clip(self.p["area"], -limit - self.p["w1"], limit - self.p["w1"],
                    out=self.p["area"])

    def first_layer(self):
        """The first layer of every area, as the engine stores it."""
        w1 = self.p["w1"][None]
        return w1 + self.p["area"] if self.areas > 1 else w1

    def quantize(self):
        return make_net(self.first_layer(), self.p["b1"], self.p["w2"][None], self.p["b2"][None],
                        self.mirror, self.screlu, self.small)


class GpuModel:
    """The same training step as Model, on the GPU through PyTorch. The weights
    live in model.p as well after sync(), for validation and export."""

    def __init__(self, model, opts, inputs, target, sigmoid_squash):
        import torch
        self.torch, self.model, self.opts, self.squash = torch, model, opts, sigmoid_squash
        name = "mps" if torch.backends.mps.is_available() else "cuda" if torch.cuda.is_available() else None
        if name is None:
            sys.exit("--gpu found no GPU that PyTorch can use")
        self.dev = torch.device(name)
        put = lambda a: torch.from_numpy(np.ascontiguousarray(a)).to(self.dev)
        self.us = put(inputs.us.astype(np.int16))
        self.target = put(target.astype(np.float32))
        self.flip, self.mirror = put(FLIP.astype(np.int64)), put(MIRROR.astype(np.int64))
        self.areas = put(inputs.areas.astype(np.int64))
        self.load()

    def load(self):
        put = lambda a: self.torch.from_numpy(np.array(a, dtype=np.float32)).to(self.dev)
        self.p = {k: put(v) for k, v in self.model.p.items()}
        self.m = {k: put(o.m) for k, o in self.opts.items()}
        self.v = {k: put(o.v) for k, o in self.opts.items()}

    def sync(self):
        for k, opt in self.opts.items():
            self.model.p[k] = self.p[k].cpu().numpy()
            opt.m, opt.v = self.m[k].cpu().numpy(), self.v[k].cpu().numpy()

    def perspective(self, features):
        """Dense inputs and the king area, see Inputs.dense."""
        torch, model = self.torch, self.model
        is_king = (features >= 320) & (features < 384)
        king = (features * is_king).sum(dim=1) - 320
        if model.mirror:
            flip = (king & 7) > 3
            features = torch.where(flip[:, None], self.mirror[features], features)
            king = torch.where(flip, king ^ 7, king)
        x = torch.zeros((len(features), INPUT + 1), device=self.dev)
        x.scatter_(1, features, 1.0)
        return x[:, :INPUT], self.areas[king]

    def accumulate(self, x, area, grads=None, dpre=None):
        """Forward without dpre, otherwise adds to the first layer gradients."""
        torch, p = self.torch, self.p
        if dpre is None:
            pre = x @ p["w1"] + p["b1"]
        else:
            grads["w1"] += x.T @ dpre
            grads["b1"] += dpre.sum(dim=0)
        if self.model.areas > 1:
            for a in range(self.model.areas):
                sel = (area == a).to(torch.float32)[:, None]
                if dpre is None:
                    pre = pre + sel * (x @ p["area"][a])
                else:
                    grads["area"][a] += x.T @ (sel * dpre)
        return pre if dpre is None else None

    def step(self, rows):
        torch, model, p = self.torch, self.model, self.p
        rows = torch.from_numpy(rows).to(self.dev)
        us = self.us[rows].to(torch.int64)
        t = self.target[rows]
        bucket = ((us != PAD).sum(dim=1) - 1) * model.buckets // 32
        x1, a1 = self.perspective(us)
        x2, a2 = self.perspective(self.flip[us])
        clipped = torch.cat([self.accumulate(x1, a1), self.accumulate(x2, a2)], dim=1).clamp(0, 1)
        act = clipped * clipped if model.screlu else clipped
        out = (act * p["w2"][bucket]).sum(dim=1) + p["b2"][bucket]
        if self.squash:
            chance = torch.sigmoid(out * self.squash)
            loss = ((chance - t) ** 2).mean()
            dout = (2.0 / len(t)) * (chance - t) * chance * (1 - chance) * self.squash
        else:
            loss = ((out - t) ** 2).mean()
            dout = (2.0 / len(t)) * (out - t)
        d = torch.zeros((len(t), model.buckets), device=self.dev)
        d.scatter_(1, bucket[:, None], dout[:, None])
        grads = {k: torch.zeros_like(v) for k, v in p.items() if k in ("w1", "b1", "area")}
        grads["w2"], grads["b2"] = d.T @ act, d.sum(dim=0)
        dpre = (d @ p["w2"]) * ((clipped > 0) & (clipped < 1))
        if model.screlu:
            dpre = dpre * 2 * clipped
        self.accumulate(x1, a1, grads, dpre[:, :model.hidden])
        self.accumulate(x2, a2, grads, dpre[:, model.hidden:])
        for k, g in grads.items():
            opt = self.opts[k]
            opt.t += 1
            self.m[k].mul_(0.9).add_(g, alpha=0.1)
            self.v[k].mul_(0.999).addcmul_(g, g, value=0.001)
            size = opt.lr * np.sqrt(1 - 0.999 ** opt.t) / (1 - 0.9 ** opt.t)
            p[k].addcdiv_(self.m[k], self.v[k].sqrt().add_(1e-8), value=-float(size))
        limit = 1.0 if model.small else WEIGHT_CLIP
        p["w1"].clamp_(-limit, limit)
        p["w2"].clamp_(-WEIGHT_CLIP, WEIGHT_CLIP)
        if model.areas > 1:
            p["area"].copy_(torch.minimum(torch.maximum(p["area"], -limit - p["w1"]), limit - p["w1"]))
        return loss


def find_data(patterns):
    paths = []
    for pattern in patterns:
        paths.extend(sorted(glob.glob(pattern)))
    if not paths:
        sys.exit("no data files matched")
    return paths


def train(args):
    data = load_dataset(find_data(args.data), args.cache, args.jobs)
    train_rows, val_rows = split_validation(data["shards"])
    # The score is only used on positions where nothing is about to be captured
    train_rows = train_rows[data["quiet"][train_rows] == 1]
    val_rows = val_rows[data["quiet"][val_rows] == 1]
    if args.positions:
        train_rows = train_rows[:: max(1, len(train_rows) // args.positions)][:args.positions]
    n = len(train_rows)
    print(f"dataset: {n} training and {len(val_rows)} validation positions, hidden size "
          f"{args.hidden}, {args.buckets} buckets, {args.areas} king areas"
          f"{', mirrored' if args.mirror else ''}{', SCReLU' if args.screlu else ''}")
    if n < args.batch:
        sys.exit(f"fewer training positions than one batch ({args.batch}), lower --batch")
    if args.areas > 1 and not args.mirror:
        sys.exit("--areas needs --mirror")
    warn_hidden(args.hidden)

    model = Model(args.hidden, args.areas, args.buckets, args.mirror, args.screlu,
                  np.random.default_rng(42), args.small)
    if args.init:
        model.load(read_net(args.init))
        print(f"warm start from {args.init}")
    inputs = Inputs(data["us"], args.mirror, args.areas)
    opts = {k: Adam(v.shape, args.lr) for k, v in model.p.items()}
    batch = args.batch
    score = data["score"] * np.float32(args.label_scale)
    result, known = data["result"].astype(np.float32), data["result"] != UNKNOWN

    # "sigmoid" squashes scores to win probability space, "cp" trains on
    # the raw scores which keeps gradients alive for large advantages
    squash = np.float32(SCALE / args.wdl_scale)  # network output to sigmoid argument
    if args.loss == "sigmoid":
        target = sigmoid(score / np.float32(args.wdl_scale))
        target = np.where(known, (1 - args.result_share) * target
                          + args.result_share * (result + 1) / 2, target).astype(np.float32)
    else:
        if args.result_share:
            sys.exit("--result-share needs --loss sigmoid")
        target = score / SCALE

    decay_at = {max(1, int(args.epochs * 0.6)), max(2, int(args.epochs * 0.85))}
    # Everything needed to continue after an interruption, saved every epoch
    checkpoint = args.out + ".ckpt.npz"
    settings = [str(x) for x in (args.hidden, args.epochs, batch, args.loss, args.lr, n,
                                 args.wdl_scale, args.label_scale, args.buckets, args.areas,
                                 args.mirror, args.screlu, args.result_share, args.small)]
    first_epoch = 1
    if args.resume:
        state = np.load(checkpoint)
        if state["settings"].tolist() != settings:
            sys.exit(f"{checkpoint} was written with other settings or data: "
                     f"{state['settings'].tolist()}, now {settings}")
        for k, opt in opts.items():
            model.p[k], opt.m, opt.v = state[k], state["m_" + k], state["v_" + k]
            opt.t, opt.lr = int(state["t"]), float(state["lr"])
        first_epoch = int(state["epoch"]) + 1
        print(f"resuming at epoch {first_epoch} from {checkpoint}")

    gpu = None
    if args.gpu:
        gpu = GpuModel(model, opts, inputs, target, float(squash) if args.loss == "sigmoid" else 0)

    for epoch in range(first_epoch, args.epochs + 1):
        if epoch in decay_at:
            for opt in opts.values():
                opt.lr *= 0.3
            print(f"learning rate decayed to {opts['w1'].lr:.2e}")
        # Seeded per epoch so a resumed run shuffles like an uninterrupted one
        order = np.random.default_rng([42, epoch]).permutation(train_rows)
        losses = []
        for start in range(0, n - batch + 1, batch):
            rows = order[start:start + batch]
            if gpu:
                losses.append(gpu.step(rows))
                continue
            x, t = inputs.batch(rows), target[rows]
            out, state = model.forward(x)
            if args.loss == "sigmoid":
                p = sigmoid(out * squash)
                losses.append(np.mean((p - t) ** 2))
                dout = (2.0 / batch) * (p - t) * p * (1.0 - p) * squash
            else:
                losses.append(np.mean((out - t) ** 2))
                dout = (2.0 / batch) * (out - t)
            for k, grad in model.backward(x, state, dout.astype(np.float32)).items():
                opts[k].step(model.p[k], grad)
            model.clip()

        if gpu:
            losses = gpu.torch.stack(losses).cpu().numpy()
            gpu.sync()

        # validation over the held out slice
        out = np.concatenate([model.forward(inputs.batch(val_rows[i:i + batch]))[0]
                              for i in range(0, len(val_rows), batch)])
        pred = sigmoid(out * squash) if args.loss == "sigmoid" else out
        prob = sigmoid(out * squash)
        val_known = known[val_rows]
        # The last two compare networks that were trained in different ways
        print(f"epoch {epoch:3d}  train {np.mean(losses):.6f}  "
              f"val {np.mean((pred - target[val_rows]) ** 2):.6f}  "
              f"mean error {np.mean(np.abs(out * SCALE - score[val_rows])):.0f}  "
              f"as a chance {np.sqrt(np.mean((prob - sigmoid(score[val_rows] / args.wdl_scale)) ** 2)):.4f}  "
              f"to results {np.sqrt(np.mean((prob - (result[val_rows] + 1) / 2)[val_known] ** 2)):.4f}",
              flush=True)

        write_net(model.quantize(), args.out)
        with open(checkpoint + ".tmp", "wb") as f:
            np.savez(f, settings=settings, epoch=epoch, t=opts["w1"].t, lr=opts["w1"].lr,
                     **model.p, **{"m_" + k: o.m for k, o in opts.items()},
                     **{"v_" + k: o.v for k, o in opts.items()})
        os.replace(checkpoint + ".tmp", checkpoint)
    print(f"exported network to {args.out}")


def load_deep(paths, jobs):
    """Reads deep datagen files: features, score, best move, the score and move
    at every depth, and every legal move with its score at a low depth."""
    with multiprocessing.Pool(min(jobs, len(paths))) as pool:
        parts = pool.map(parse_deep, paths, chunksize=1)
    rows = [row for part in parts for row in part]
    print(f"loaded {len(rows)} deep positions")
    return rows, np.array([len(part) for part in parts])


def parse_deep(path):
    rows = []
    with open(path) as f:
        for line in f:
            fields = line.rstrip("\n").split(";")
            if len(fields) < 7:
                continue
            white, black, wtm = fen_features(fields[0])
            row = white if wtm else black
            piece_at = {f % 64: f // 64 for f in row}
            turn = 0 if wtm else 56

            def index(move):
                source = (ord(move[0]) - 97 + (ord(move[1]) - 49) * 8) ^ turn
                target = (ord(move[2]) - 97 + (ord(move[3]) - 49) * 8) ^ turn
                return piece_at[source] * 64 + target, target in piece_at

            depths = [part.split(":") for part in fields[5].split()]
            moves = [part.split(":") for part in fields[6].split()]
            targets = [index(m) for m, _ in moves]
            rows.append((row, int(fields[1]), index(fields[4])[0], fields[3] == "q",
                         [m for m, _ in depths], [int(s) for _, s in depths],
                         [t[0] for t in targets], sum(t[1] for t in targets),
                         [int(s) for _, s in moves]))
    return rows


def activations(net, us):
    """Output layer inputs of a finished network, 0 to 1, and the buckets."""
    qa = QA_SMALL if net["small"] else QA
    inputs = Inputs(us, net["mirror"], net["l1"].shape[0])
    inputs.areas = net["king_areas"].astype(np.int64)
    w1, b1 = (net["l1"] / qa).astype(np.float32), (net["l1_bias"] / qa).astype(np.float32)
    acts = []
    for start in range(0, len(us), 8192):
        batch = inputs.batch(np.arange(start, min(len(us), start + 8192)))
        halves = []
        for matrix, area in batch[:2]:
            pre = np.zeros((len(matrix), net["hidden"]), dtype=np.float32) + b1
            for a in np.unique(area):
                rows = np.flatnonzero(area == a)
                pre[rows] += matrix[rows] @ w1[a]
            halves.append(np.clip(pre, 0, 1))
        act = np.concatenate(halves, axis=1)
        acts.append(act * act if net["screlu"] else act)
    king = inputs.king_squares(us).astype(np.int64)
    flips = ((king & 7) > 3) & net["mirror"]
    return np.concatenate(acts), buckets_of((us != PAD).sum(axis=1), net["l2"].shape[1]), flips


def ridge(x, y, strength):
    """Least squares with a penalty on the weights, not on the constant."""
    mean_x, mean_y = x.mean(axis=0), y.mean()
    centred = (x - mean_x).astype(np.float64)
    w = np.linalg.solve(centred.T @ centred + strength * np.eye(x.shape[1]),
                        centred.T @ (y - mean_y))
    return w, mean_y - mean_x @ w


def explained(prediction, y):
    return 1 - np.mean((prediction - y) ** 2) / np.var(y)


def outputs(args):
    """Adds uncertainty, unsettled and breadth outputs to a finished network.
    Its score stays exactly as it is, the outputs only read the accumulator.
    Reports whether they predict held out positions better than simple rules
    do."""
    net = read_net(args.net)
    rows, sizes = load_deep(find_data(args.data), args.jobs)
    train_rows, val_rows = split_validation(sizes, 0.1)
    us = np.full((len(rows), MAX_FEATURES), PAD, dtype=np.uint16)
    for i, row in enumerate(rows):
        us[i, :len(row[0])] = row[0]
    act, bucket, _ = activations(net, us)
    qa = QA_SMALL if net["small"] else QA
    w, b = net["l2"][0] / QB, net["l2_bias"][0] / (qa * QB)
    value = ((act * w[bucket]).sum(axis=1) + b[bucket]) * net["scale"]

    # Labels are at 1000 per pawn, a rescaled network is not
    score = np.array([r[1] for r in rows]) * args.label_scale
    depths = np.array([r[5] for r in rows]) * args.label_scale
    # The answer changed: the score moved a lot, or another move is best and
    # the score moved a little
    jump = np.abs(depths[:, -1] - depths[:, args.shallow - 1])
    other = np.array([r[4][-1] != r[4][args.shallow - 1] for r in rows])
    unsettled = (jump > args.close) | (other & (jump > args.close / 3))
    moves_near = np.array([sum(s >= max(r[8]) - args.close / args.label_scale for s in r[8])
                           for r in rows])
    captures = np.array([r[7] for r in rows])
    targets = {
        "uncertainty": np.minimum(np.abs(score - value), args.cap),
        "unsettled": 1000.0 * unsettled,
        "breadth": 100.0 * np.minimum(moves_near, 20),
    }

    rules = np.stack([(us != PAD).sum(axis=1), captures,
                      captures > 0, np.array([len(r[8]) for r in rows]), np.abs(value),
                      np.abs(value) ** 2 / 1e4], axis=1).astype(np.float64)
    heads, biases = [net["l2"][0]], [net["l2_bias"][0]]
    is_train = np.zeros(len(rows), bool)
    is_train[train_rows] = True
    print("share of the variance explained on held out positions")
    print(f"{'output':12s} {'average':>8s} {'rules':>8s} {'network':>8s}")
    for name, y in targets.items():
        y = y.astype(np.float64)
        rw, rb = ridge(rules[train_rows], y[train_rows], 1.0)
        shared_w, shared_b = ridge(act[train_rows], y[train_rows], args.ridge)
        head_w = np.zeros((net["l2"].shape[1], act.shape[1]))
        head_b = np.zeros(net["l2"].shape[1])
        for k in range(len(head_b)):
            # Every bucket corrects the shared answer with its own positions
            sel = is_train & (bucket == k)
            head_w[k], head_b[k] = shared_w, shared_b
            if sel.sum() > 100:
                rest = y[sel] - act[sel] @ shared_w - shared_b
                dw, db = ridge(act[sel], rest, args.ridge * 10)
                head_w[k] += dw
                head_b[k] += db
        prediction = (act[val_rows] * head_w[bucket[val_rows]]).sum(axis=1) + head_b[bucket[val_rows]]
        print(f"{name:12s} {y.mean():8.0f} {explained(rules[val_rows] @ rw + rb, y[val_rows]):8.3f} "
              f"{explained(prediction, y[val_rows]):8.3f}")
        layer, bias = quantize_layer(head_w / net["scale"], head_b / net["scale"], qa)
        heads.append(layer)
        biases.append(bias)
    net["l2"], net["l2_bias"] = np.stack(heads), np.stack(biases)
    write_net(net, args.out)
    print(f"exported network to {args.out}")


POLICY_WIDTH = 96  # positions with more legal moves are left out


def parse_policy(job):
    """Positions with their legal moves and the best one, every step-th line."""
    import chess
    path, step = job
    us, legal, best = array("H"), array("H"), array("H")
    with open(path) as f:
        for number, line in enumerate(f):
            fields = line.rstrip("\n").split(";")
            if number % step or len(fields) < 5:
                continue
            white, black, wtm = fen_features(fields[0])
            row = white if wtm else black
            turn = 0 if wtm else 56
            piece_at = {f % 64: f // 64 * 64 for f in row}
            indices = []
            for move in chess.Board(fields[0]).legal_moves:
                if move.uci() == fields[4]:
                    best_index = len(indices)
                indices.append(piece_at[move.from_square ^ turn] + (move.to_square ^ turn))
            if len(indices) > POLICY_WIDTH:
                continue
            us.extend(row + [PAD] * (MAX_FEATURES - len(row)))
            legal.extend(indices + [POLICY] * (POLICY_WIDTH - len(indices)))
            best.append(best_index)
    return (np.frombuffer(us, np.uint16).reshape(-1, MAX_FEATURES),
            np.frombuffer(legal, np.uint16).reshape(-1, POLICY_WIDTH), np.frombuffer(best, np.uint16))


def policy(args):
    """Adds a policy layer to a finished network, trained to pick the best move
    of ordinary datagen files among the legal ones. Needs PyTorch and
    python-chess."""
    import torch
    paths = find_data(args.data)
    lines = sum(os.path.getsize(p) for p in paths) // 75
    step = max(1, lines // args.positions)
    with multiprocessing.Pool(args.jobs) as pool:
        parts = pool.map(parse_policy, [(p, step) for p in paths], chunksize=1)
    us, legal, best = (np.concatenate([part[i] for part in parts]) for i in range(3))
    train_rows, val_rows = split_validation([len(part[0]) for part in parts], 0.02)
    net = read_net(args.net)
    print(f"{len(train_rows)} training and {len(val_rows)} validation positions", flush=True)

    dev = torch.device("mps" if torch.backends.mps.is_available() else "cuda" if
                       torch.cuda.is_available() else "cpu")
    put = lambda a, kind: torch.from_numpy(np.asarray(a).astype(kind)).to(dev)
    legal_t, best_t = put(legal, np.int16), put(best, np.int64)
    w = torch.zeros((POLICY + 1, 2 * net["hidden"]), device=dev, requires_grad=True)
    b = torch.zeros(POLICY + 1, device=dev, requires_grad=True)
    opt = torch.optim.Adam([w, b], lr=args.lr)
    # The accumulator never changes, so it is only worked out once
    act, _, flip = activations(net, us)
    act_t, flip_t = put(act * 255, np.uint8), put(flip, np.int64)
    del act

    def logits(rows):
        moves = legal_t[rows].to(torch.int64)
        real = moves != POLICY
        moves = torch.where(real, moves ^ (7 * flip_t[rows])[:, None], moves)
        z = (act_t[rows].to(torch.float32) / 255) @ w.T + b
        return z.gather(1, moves).masked_fill(~real, -1e9)

    steps = len(train_rows) // args.batch * args.epochs
    schedule = torch.optim.lr_scheduler.OneCycleLR(opt, args.lr, total_steps=steps)
    for epoch in range(1, args.epochs + 1):
        order = torch.from_numpy(np.random.default_rng(epoch).permutation(train_rows)).to(dev)
        for start in range(0, len(order) - args.batch + 1, args.batch):
            rows = order[start:start + args.batch]
            loss = torch.nn.functional.cross_entropy(logits(rows), best_t[rows])
            opt.zero_grad()
            loss.backward()
            opt.step()
            schedule.step()
            with torch.no_grad():
                w.clamp_(-WEIGHT_CLIP, WEIGHT_CLIP)
        with torch.no_grad():
            top = [torch.stack([(logits(put(part, np.int64)).topk(3).indices ==
                                 best_t[put(part, np.int64)][:, None])[:, :k].any(dim=1).float().mean()
                                for k in (1, 3)]) for part in np.array_split(val_rows, 50)]
            first, three = torch.stack(top).mean(dim=0).tolist()
        print(f"epoch {epoch:2d}: loss {loss.item():.3f}, best move first {first:.3f}, "
              f"in the first three {three:.3f}", flush=True)
    net["policy"], net["policy_bias"] = quantize_layer(
        w.detach().cpu().numpy()[:POLICY], b.detach().cpu().numpy()[:POLICY],
        QA_SMALL if net["small"] else QA)
    write_net(net, args.out)
    print(f"exported network to {args.out}")


def quantize_layer(w, b, qa):
    limit = 127 if qa == QA_SMALL else 32767
    return (np.clip(np.round(w * QB), -limit, limit).astype(np.int32),
            np.round(np.asarray(b, dtype=np.float64) * qa * QB).astype(np.int64))


def make_net(w1, b1, w2, b2, mirror=False, screlu=False, small=False):
    """An integer network from float weights: w1 (areas, INPUT, hidden),
    w2 (heads, buckets, 2 * hidden)."""
    qa = QA_SMALL if small else QA
    l2, l2_bias = quantize_layer(w2, b2, qa)
    return {
        "hidden": w1.shape[2], "mirror": mirror, "screlu": screlu, "small": small,
        "scale": SCALE,
        "l1": np.clip(np.round(w1 * qa), -32768, 32767).astype(np.int32),
        "l1_bias": np.clip(np.round(b1 * qa), -32768, 32767).astype(np.int32),
        "l2": l2, "l2_bias": l2_bias, "policy": None, "policy_bias": None,
        "king_areas": np.array([int(c) for row in KING_AREAS[w1.shape[0]] for c in row], np.uint8),
    }


def write_net(net, path):
    """Writes a network, as version 1 if it uses none of the options."""
    areas, heads, buckets = net["l1"].shape[0], *net["l2"].shape[:2]
    flags = (FLAG_SCRELU * net["screlu"] | FLAG_MIRROR * net["mirror"]
             | FLAG_SMALL * net["small"]
             | FLAG_POLICY * (net["policy"] is not None))
    with open(path, "wb") as f:
        if flags or areas * heads * buckets > 1 or net["scale"] != SCALE:
            f.write(struct.pack("<9I", MAGIC, VERSION_2, INPUT, net["hidden"], flags, areas,
                                buckets, heads, net["scale"]))
            f.write(net["king_areas"].tobytes())
        else:
            f.write(struct.pack("<4I", MAGIC, VERSION, INPUT, net["hidden"]))
        for key in ("l1", "l1_bias", "l2", "l2_bias", "policy", "policy_bias"):
            if net[key] is not None:
                wide = key in ("l2_bias", "policy_bias")
                narrow = net["small"] and key != "l1_bias"
                f.write(net[key].astype("<i4" if wide else "i1" if narrow else "<i2").tobytes())


def read_net(path):
    with open(path, "rb") as f:
        blob = f.read()
    head = struct.unpack("<4I", blob[:16]) if len(blob) >= 16 else (0,) * 4
    if head[0] != MAGIC or head[1] not in (VERSION, VERSION_2) or head[2] != INPUT:
        sys.exit(f"{path} is not a compatible network file")
    hidden, flags, areas, buckets, heads, pos = head[3], 0, 1, 1, 1, 16
    king_areas, scale = np.zeros(64, np.uint8), SCALE
    if head[1] == VERSION_2:
        flags, areas, buckets, heads, scale = struct.unpack("<5I", blob[16:36])
        king_areas = np.frombuffer(blob, np.uint8, 64, 36)
        pos = 100
    net = {"hidden": hidden, "scale": scale, "mirror": bool(flags & FLAG_MIRROR),
           "screlu": bool(flags & FLAG_SCRELU), "small": bool(flags & FLAG_SMALL),
           "king_areas": king_areas,
           "policy": None, "policy_bias": None}
    size = 1 if net["small"] else 2
    layout = [("l1", (areas, INPUT, hidden), size), ("l1_bias", (hidden,), 2),
              ("l2", (heads, buckets, 2 * hidden), size), ("l2_bias", (heads, buckets), 4)]
    if flags & FLAG_POLICY:
        layout += [("policy", (POLICY, 2 * hidden), size), ("policy_bias", (POLICY,), 4)]
    expected = pos + sum(int(np.prod(shape)) * size for _, shape, size in layout)
    if len(blob) != expected:
        sys.exit(f"{path} has {len(blob)} bytes, expected {expected}")
    for key, shape, size in layout:
        count = int(np.prod(shape))
        net[key] = np.frombuffer(blob, f"<i{size}", count, pos).reshape(shape).astype(np.int64)
        pos += count * size
    return net


def rescale(args):
    """Changes the units of a network's output, without any rounding."""
    net = read_net(args.net)
    if len(net["l2"]) > 1:
        sys.exit("rescale before adding outputs, chances and counts have no pawn value")
    net["scale"] = round(net["scale"] * args.factor)
    write_net(net, args.out)
    print(f"exported network to {args.out}")


def shrink(args):
    """Converts a network to 8 bit weights, about half the size."""
    net = read_net(args.net)
    if net["small"]:
        sys.exit(f"{args.net} has 8 bit weights already")
    ratio = QA_SMALL / QA
    for key, factor in (("l1", ratio), ("l1_bias", ratio), ("l2", 1), ("l2_bias", ratio),
                        ("policy", 1), ("policy_bias", ratio)):
        if net[key] is None:
            continue
        value = np.round(net[key] * factor)
        if not key.endswith("bias"):
            over = np.abs(value) > 127
            print(f"{key}: {over.mean():.4%} of the weights do not fit and are cut off")
            value = np.clip(value, -127, 127)
        net[key] = value.astype(np.int64)
    net["small"] = True
    write_net(net, args.out)
    print(f"exported network to {args.out}")


def widen(args):
    """Repeats every neuron, the output stays the same. For speed tests."""
    net = read_net(args.net)
    half = net["hidden"]
    net["l1"] = np.concatenate([net["l1"]] * 2, axis=2)
    net["l1_bias"] = np.concatenate([net["l1_bias"]] * 2)
    first = np.floor_divide(net["l2"], 2)
    rest = net["l2"] - first
    net["l2"] = np.concatenate([first[..., :half], rest[..., :half],
                                first[..., half:], rest[..., half:]], axis=2)
    net["policy"] = net["policy_bias"] = None
    net["hidden"] = 2 * half
    write_net(net, args.out)
    print(f"exported network to {args.out}")


def truncated(a, b):
    """C division, which rounds towards zero."""
    return abs(a) // b * (1 if a >= 0 else -1)


def evaluate(net, fen):
    """Every output for a FEN with the same integer math as the engine, and
    the policy scores by piece type and target square."""
    white, black, wtm = fen_features(fen)
    qa = QA_SMALL if net["small"] else QA
    acts = []
    for features in ((white, black) if wtm else (black, white)):
        king = next(f for f in features if 320 <= f < 384) - 320
        flip = 7 if net["mirror"] and king & 7 > 3 else 0
        area = net["king_areas"][king ^ flip]
        acc = net["l1_bias"] + net["l1"][area][np.array(features) ^ flip].sum(axis=0)
        acts.append(np.clip(acc, 0, qa))
        if not acts[1:]:
            own_flip = flip
    act = np.concatenate(acts)

    def output(weights, bias):
        if net["small"]:
            total = (truncated(int((act * act >> 7) @ weights) * 128, qa) if net["screlu"]
                     else int(act @ weights))
        else:
            total = truncated(int(act * act @ weights), qa) if net["screlu"] else int(act @ weights)
        return total + int(bias)

    bucket = buckets_of(len(white), net["l2"].shape[1])
    heads = [truncated(output(w[bucket], b[bucket]) * net["scale"], qa * QB)
             for w, b in zip(net["l2"], net["l2_bias"])]
    policy = None
    if net["policy"] is not None:
        policy = [output(net["policy"][i ^ own_flip], net["policy_bias"][i ^ own_flip])
                  for i in range(POLICY)]
    return heads, policy


def check(args):
    """Quantized eval of a FEN, for comparison with the engine."""
    net = read_net(args.net)
    warn_hidden(net["hidden"])
    heads, _ = evaluate(net, START_FEN if args.fen == "startpos" else args.fen)
    print(*heads)


def random_net(args):
    rng = np.random.default_rng(args.seed)
    hidden = args.hidden
    net = make_net(rng.uniform(-0.05, 0.05, (args.areas, INPUT, hidden)),
                   rng.uniform(-0.02, 0.02, hidden),
                   rng.uniform(-0.5, 0.5, (args.heads, args.buckets, 2 * hidden)),
                   rng.uniform(-0.5, 0.5, (args.heads, args.buckets)), args.mirror, args.screlu)
    if args.policy:
        net["policy"], net["policy_bias"] = quantize_layer(
            rng.uniform(-0.5, 0.5, (POLICY, 2 * hidden)), rng.uniform(-0.5, 0.5, POLICY), QA)
    write_net(net, args.out)
    if args.small:
        args.net = args.out
        shrink(args)
    print(f"exported network to {args.out}")


def embed(args):
    hidden = read_net(args.net)["hidden"]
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


def add_layout(p):
    p.add_argument("--hidden", type=int, default=engine_hidden(),
                   help="default: NNUE_HIDDEN in src/types.h")
    p.add_argument("--buckets", type=int, default=1, choices=[1, 2, 4, 8],
                   help="output weights by the number of pieces left")
    p.add_argument("--mirror", action="store_true", help="keep the own king on files a to d")
    p.add_argument("--areas", type=int, default=1, choices=sorted(KING_AREAS),
                   help="first layer weights by king area, needs --mirror")
    p.add_argument("--screlu", action="store_true", help="square the clipped activations")
    p.add_argument("--small", action="store_true",
                   help="8 bit weights, about 30 percent faster in the engine")

def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("train")
    p.add_argument("--data", nargs="+", required=True, help="datagen output files or globs")
    p.add_argument("--out", default="craig.nnue")
    p.add_argument("--cache", default=None, help="npz cache for the parsed dataset, rebuilt when the data files change")
    p.add_argument("--jobs", type=int, default=4, help="processes that parse data files")
    p.add_argument("--gpu", action="store_true", help="train on the GPU, needs PyTorch")
    p.add_argument("--positions", type=int, default=0,
                   help="train on this many positions only, spread over the data")
    add_layout(p)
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
    p.add_argument("--result-share", type=float, default=0.0,
                   help="with --loss sigmoid, how much of the target is the game's result")
    p.add_argument("--resume", action="store_true",
                   help="continue an interrupted run from <out>.ckpt.npz")
    p.set_defaults(func=train)

    p = sub.add_parser("outputs")
    p.add_argument("--net", required=True, help="finished network, its score is kept")
    p.add_argument("--data", nargs="+", required=True, help="files of deep datagen runs")
    p.add_argument("--out", required=True)
    p.add_argument("--jobs", type=int, default=4)
    p.add_argument("--label-scale", type=float, default=1.0,
                   help="factor on every score, to bring labels to the network's scale")
    p.add_argument("--shallow", type=int, default=4,
                   help="depth whose answer is compared with the last one")
    p.add_argument("--close", type=float, default=200,
                   help="score difference that counts as another answer, in the network's units")
    p.add_argument("--cap", type=float, default=2000, help="largest uncertainty")
    p.add_argument("--ridge", type=float, default=30.0)
    p.set_defaults(func=outputs)

    p = sub.add_parser("policy")
    p.add_argument("--net", required=True, help="finished network, its other outputs are kept")
    p.add_argument("--data", nargs="+", required=True, help="ordinary datagen files")
    p.add_argument("--out", required=True)
    p.add_argument("--jobs", type=int, default=4)
    p.add_argument("--positions", type=int, default=2000000)
    p.add_argument("--epochs", type=int, default=8)
    p.add_argument("--batch", type=int, default=4096)
    p.add_argument("--lr", type=float, default=5e-3)
    p.set_defaults(func=policy)

    p = sub.add_parser("random-net")
    p.add_argument("--out", required=True)
    add_layout(p)
    p.add_argument("--heads", type=int, default=1)
    p.add_argument("--policy", action="store_true")
    p.add_argument("--seed", type=int, default=1234)
    p.set_defaults(func=random_net)

    p = sub.add_parser("rescale")
    p.add_argument("--net", required=True)
    p.add_argument("--factor", type=float, required=True)
    p.add_argument("--out", required=True)
    p.set_defaults(func=rescale)

    for name, func in (("shrink", shrink), ("widen", widen)):
        p = sub.add_parser(name)
        p.add_argument("--net", required=True)
        p.add_argument("--out", required=True)
        p.set_defaults(func=func)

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
