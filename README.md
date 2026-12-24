# Craig Engine
This is a chess engine program that I have been working on for a while in a competition with a friend. It implements the [UCI interface](https://gist.github.com/DOBRO/2592c6dad754ba67e6dcaec8c90165bf) and can be used with most chess GUIs.

## Features
- Bitboard representation
- Move generation
- Move pruning and Sorting
- Evaluation function
- NNUE evaluation ((768→256)x2 network with an incrementally updated accumulator)
- Alpha-Beta Pruning
- Position Hashing
- Transposition
  
## Installation
The engine should work both on UNIX and Windows systems. The project is built by running make release in the src directory, and it should produce executables for all platforms.

## NNUE
The engine evaluates with a small neural network when one is available, and falls back
to the classical evaluation otherwise. A default network is compiled into the binary
(`src/nnue/nnue_net.c`); a `craig.nnue` file in the working directory or the
`EvalFile` UCI option overrides it.

### Network size
`NNUE_HIDDEN` in `src/types.h` is the only place the hidden size is set; the trainer
reads its default from there. The engine rejects a network of any other size with an
`info string` naming both sizes. It then keeps the network it already had, or uses the
classical evaluation if there is none. `embed` refuses a network that does not match.

### Labels and scale
Datagen labels positions with the classical evaluation unless `net` is given as a last
argument. A network passes its own mistakes on to the next one, so only use `net` with one
that `trainer/material_table.py` approves of. The limits on scores are in pawns of the
labelling evaluation (`src/datagen.c`). Too tight limits drop every position with a piece
more, and the network never learns what a piece is worth.

Lines are `fen;score;result;kind;best`, for the side to move. The result is 1, 0 or -1 and
empty when a game was cut off. Kind `q` means that the best move is quiet: only those
positions train the score and count towards the number asked for. Kind `n` is a capture or
a promotion. The trainer also reads files with fewer fields.

A deep run (`datagen N DEPTH SEED FILE net deep`) is for the extra outputs below. It adds the
best move and score at every depth, and a score for every legal move. It starts each
position with an empty hash table, or the low depths would only repeat deeper searches.

A network outputs the units of its labels. Keep that at 1000 per pawn, the scale of the
classical evaluation, the exchange values and the margins in `src/params.h`:
- Classical labels already have it. For `net` labels, pass `--label-scale` with 1000
  divided by the pawn value that datagen prints.
- `rescale --net a.nnue --factor 0.5 --out b.nnue` changes the scale of a finished network,
  to correct it or to try the search margins with another pawn value.
- The embedded network is the exception: it was trained at 1000 per pawn and rescaled by
  0.4, because the pruning margins were tuned for that scale. Of 400 games each against the
  previous network, it scored +326 Elo rescaled and +260 as trained. To compare a new
  network with it, rescale the new one by 0.4 as well, or retune the margins.
- `NNUE_SCALE` (400) is a fixed point factor and has nothing to do with pawns.

Check every new network before a match. The table shows what each piece is worth and should
be near 1000, 3500, 3600, 5000 and 10000, or the same ratios for a rescaled network:
```
python3 trainer/material_table.py src/craig.engine --net data/new.nnue
```

### Network options
The network file says which of these it uses, so one engine plays all of them. Only the
hidden size is fixed when the engine is built.

| `train` option | What it does |
|---|---|
| `--buckets 8` | Own output weights by the number of pieces left |
| `--mirror` | Flips the board sideways to keep the own king on files a to d |
| `--areas 4` | Own first layer weights by king area, needs `--mirror` |
| `--screlu` | Squares the clipped activations |
| `--small` | 8 bit weights: about 30% more nodes per second |

`outputs` adds more outputs to a finished network from deep datagen files, without
changing its score:
- uncertainty, how far off the score may be: scales the reverse futility margin
- unsettled, the chance that a deeper search finds another answer: scales the thinking time
- breadth, how many moves are close to the best: late moves are reduced sooner when it is low
`policy` adds a policy layer in the same way, from ordinary datagen files. It orders the
moves from `POLICY_DEPTH` on. Both need the network to be rescaled first.

`outputs` prints how much of each the network can predict on held out positions, next to what
simple rules can. The search settings for these are in `src/params.h`.

### Training a larger network
Recommended: 512 hidden, on 20M positions at depth 5 to start with, growing towards 50M
if validation loss is still improving. These are judgement calls, not tested results:
- 512 doubles the network to about 395,000 weights, and 20M positions gives about 50 per
  weight. A larger network also makes every node slower, so 1024 is a poor next step
  until 512 has won a match.
- Train a 256 network on the same data as well (step 3). Otherwise a gain could come from
  the data alone.

Run everything from the repository root. `data/` is ignored by git.
```
# 1. Keep the current engine, as the data generator and as the match opponent.
mkdir -p data
(cd src && make l_release)
cp src/craig.engine data/craig-256.engine

# 2. Generate 20 shards of 1M positions, 6 at a time. Each process uses a 256 MB hash
#    table. Every shard needs its own seed. Rerunning a seed overwrites its shard, so
#    add data later with new seeds (1021 1050, ...). An interrupted shard is usable.
#    Each process must print "datagen labels: classical evaluation, 1000 per pawn".
(cd data && seq 1001 1020 | xargs -P 6 -I{} nice -n 19 \
    ./craig-256.engine datagen 1000000 5 {} shard_{}.txt)
# Optional: count positions that occur more than once (expect a small share)
cut -d' ' -f1-4 data/shard_*.txt | sort | uniq -d | wc -l

# 3. Set NNUE_HIDDEN to 512 in src/types.h, then train. After an interruption, repeat
#    the same command with --resume; it continues from the last finished epoch.
nice -n 19 python3 trainer/train_nnue.py train --data 'data/shard_*.txt' \
    --cache data/cache.npz --epochs 20 --out data/net512.nnue
#    The 256 control (its size warning is expected)
nice -n 19 python3 trainer/train_nnue.py train --data 'data/shard_*.txt' \
    --cache data/cache.npz --epochs 20 --hidden 256 --out data/net256.nnue

#    Material check of the control; step 5 checks the 512 network
python3 trainer/material_table.py data/craig-256.engine --net data/net256.nnue

# 4. Embed and rebuild
python3 trainer/train_nnue.py embed --net data/net512.nnue --out src/nnue/nnue_net.c
(cd src && make l_release)
cp src/craig.engine data/craig-512.engine

# 5. Check: both commands must print the same number, for several FENs
FEN="r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1"
python3 trainer/train_nnue.py check --net data/net512.nnue --fen "$FEN"
(echo "position fen $FEN"; echo eval; sleep 1; echo quit) | data/craig-512.engine | grep "string eval"

python3 trainer/material_table.py data/craig-512.engine

# 6. Match test: an SPRT on the performance cores. There must be no craig.nnue in the
#    repository root, both engines would try to load it.
python3 test.py data/craig-512.engine data/craig-256.engine
```
To match test the 256 control, set `NNUE_HIDDEN` back to 256, then repeat steps 4 to 6
with `net256.nnue` and a different engine name. Commit `src/types.h` and
`src/nnue/nnue_net.c` together, and only if the new network wins.

Cost, from tiny samples on an M2 that was busy with other work (5000 positions, three
training batches). Treat these as rough extrapolations:
- Datagen: about 85 positions per CPU-second at depth 5 with classical labels, measured
  on the efficiency cores. 20M positions are therefore about 65 CPU-hours, divided by the
  number of processes. The performance cores are faster.
- Training at 512: about 15,000 positions per CPU-second, so 20 epochs of 20M is about
  7 CPU-hours. 256 takes roughly half of that.
- Memory: 68 bytes per position for the dataset, 1.4 GB for 20M, plus working copies.

Limits to know about:
- Game results only count with `--loss sigmoid --result-share`.
- Duplicate positions are not removed.
- The last 1% of each shard is held out for validation, so games are not split between
  training and validation (except one per shard at the boundary).

## Testing
`test.py` needs Python 3.8+ with `python-chess`. The first match downloads the opening
book and builds [fastchess](https://github.com/Disservin/fastchess) in `test/`, which git
ignores; `--test-dir` uses an existing copy.
```
# SPRT (0 to 5 Elo) at 8+0.08, one game per performance core
python3 test.py new.engine old.engine

# A fixed number of games. --hash gives both engines the same hash size, releases
# before the 64 MB default used less.
python3 test.py match new.engine old.engine --games 200 --hash 64

# Against Stockfish limited to an Elo rating
python3 test.py match new.engine stockfish --elo 2000 --games 100

# Against an engine that ends lines with extra carriage returns, which fastchess
# would otherwise report as illegal moves
python3 test.py match new.engine ../LukeChessAwesome/Chessbot/chess --strip-cr --games 100

# Puzzles: the first engine is the baseline. --time is for strength, --depth is repeatable.
python3 test.py puzzles puzzles/WAC.epd old.engine new.engine --time 0.5
python3 test.py puzzles puzzles/WAC.epd old.engine new.engine --depth 8
```
Games are saved in `test/results/`. The summary counts time losses, illegal moves,
disconnects and stalls for each engine: check these before trusting a score. Repeat an
opening order with `--seed`. `python3 test.py match --help` lists all options.

`puzzles/WAC.epd` (300 positions) is the easier set, `puzzles/ERET.epd` (111) the harder
one. The source and license of WAC are in `puzzles/WAC.LICENSE`.

## Acknowledgements
Shout out to the [Chess Programming WIKI](https://chessprogramming.org/)
