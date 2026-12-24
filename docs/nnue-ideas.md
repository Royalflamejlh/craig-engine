# NNUE ideas

Design notes from December 2026. The first section has what was built and tested; the rest
is the original plan, with its guesses left as they were.

## Results

Matches at 3+0.03 unless noted, Elo with its 95% range.

| Idea | Outcome |
|---|---|
| 15M positions labelled by the network, mirroring, 8 buckets, 8 bits | **+308** (267 to 358), 300 games |
| The same with 18M positions | another +20 (-2 to 43), 600 games. **Embedded.** +317 (280 to 361) against the network before all this, 400 games at 4+0.04 |
| 8 bit weights | 31% more nodes per second at 256 neurons |
| Keeping old accumulators instead of undoing moves | 11 to 13% faster, same search |
| Mirroring | Validation loss 3.99 to 3.85 on 4M positions |
| Output buckets | 3.99 to 3.91, with mirroring 3.76 |
| SCReLU | Worse, 4.04 |
| 512 neurons in 8 bits | 15M positions: -18 (-45 to 8) against 256. More accurate but slower |
| 4 king areas, 18M positions | Worse on held out positions than without, not played |
| Sigmoid loss | 13 (-10 to 35) against the 15M network, no better than the plain loss |
| Sigmoid loss with 25% game result | -10 (-33 to 14) |
| Policy layer from depth 4 | 0 (-21 to 21). Best move first 21%, in the first three 42% |
| Uncertainty for the reverse futility margin | +2 (-19 to 23). Explains 22% of the variance, simple rules 16% |
| Breadth for late move reductions | -14 (-35 to 7), although it searched 7% fewer nodes. Explains 36%, rules 17% |
| Depth ("unsettled") for thinking time | -12 (-33 to 9). Explains only 3 to 4%, so it is close to unpredictable |

The extra outputs were fitted on a finished network, which protects its score but limits
them to what the score needed. They are supported by the engine and the trainer and stay
off, because the embedded network does not have them. Only one or two settings were tried.

Not built: threat inputs, castling rights, move count as an input, and the draw chance
output.

The first move tried already causes 86 to 93% of the cutoffs from depth 4 on, but only 77
to 84% at depth 2 and 3, where a policy layer costs too much. Better history tables could
help there.

## Where we were

`768 inputs -> 256 neurons per side -> 1 score`, about 197,000 weights, 395 KB.

- **Inputs:** piece type x colour x square, on or off. Black's view swaps the colours and
  flips the board, so both views share weights.
- **Accumulator:** 256 running totals per view, updated lazily with the few inputs a move
  changes.
- **Output:** both views (side to move first) clipped to 0..1, times 512 weights, summed.
- **Numbers:** 16-bit weights, first layer scaled by 255, output layer by 64.
- **Training:** 4M positions labelled by the classical evaluation with a shallow search.
  Output rescaled by 0.4 to suit the pruning margins.
- **Result:** +326 Elo against the previous network (400 games, 4+0.04).

Validation error stopped improving about halfway through training, at a mean of 0.46
pawns. **Data is the limit now**, not precision, and probably not size.

## The design rule

First-layer inputs must be on or off, and only a few may change per move. Otherwise the
accumulator has to be rebuilt and the speed is lost.

Anything else can enter **after** the accumulator. That part is recalculated for every
evaluation, so it only has to be cheap to work out.

## 1. More and better data

Everything else depends on this.

- Generate 20M or more positions at depth 5.
- Mix the game result into the training target. The files already hold it, but the trainer
  ignores it.
- Learn in rounds: once Craig is stronger, label new positions with its own search and
  network, train, repeat. Check piece values each round (`trainer/material_table.py`),
  because a network passes on its mistakes.
- Save extra fields in the same run, since adding them later means generating again:

| Field | Needed for |
|---|---|
| Score and best move at every depth | Uncertainty, breadth, depth |
| Best move at the final depth | Policy layer |
| Game result (already saved) | Better scores, draw chance |

The deep runs of `datagen` save all of this, ordinary runs only the best move.

## 2. A better score

| Idea | Why | Cost |
|---|---|---|
| **Output buckets** | Separate output weights by pieces left, so endgames get their own | Almost none |
| **SCReLU** (squared clipping) | The same neurons capture more complex patterns | Slightly slower |
| **Mirroring** | Flip the board when the king is on the left half. The network learns half as much, so data goes about twice as far | Rebuild when the king crosses the middle |
| **King buckets** | A piece's value can depend on where its king is | N areas = N times the first-layer weights, needs much more data |
| **Threat inputs** ("knight attacks queen") | Tactical knowledge without search | Complicated, several changes per move |
| **Castling rights** | Small gain | Almost none |
| **Move count** | `zw_search` already has it for the side to move. Use it to pick output weights or feed a small extra layer; as a plain input it only adds a constant per move | Small, but the network may already guess it |

Leave out of the network: the 50-move counter (scale the final score instead) and
repetition (the search handles it).

## 3. Size and precision

**512 neurons in 8 bits** is about the same size as 256 in 16 bits.

- Output weights already fit in 8 bits (largest is 44). Its inputs would have to be clipped
  to 0..127 instead of 0..255.
- 5.6% of first-layer weights are too big at today's scale, 0.13% at half scale. Limit them
  during training so that none are.
- Output layer work stays about the same. Accumulator updates still need 16-bit totals, so
  they take **about twice as long**, and positions get 1 KB bigger to copy.
- Fewer bits never make the network smarter, they only pay for more neurons.

Do it in this order, so a failure can be traced: train 256 and 512 on the same data in 16
bits, then convert to 8 bits only if 512 wins. First measure how much of the search time
the network takes.

Rejected: **1-bit weights** (each weight matters in a small network) and **64-bit weights**
(about 4x slower, and rounding is tiny next to the 0.46 pawn error).

## 4. More than one output

Extra outputs share the accumulator, so each costs about 512 multiply-adds.

| Output | Learns from | Used for |
|---|---|---|
| **Uncertainty** (complexity) | How far a shallow score was from a deeper one | Pruning margins |
| **Breadth** | How many moves score close to the best | LMR, late move pruning |
| **Depth** | Whether searching deeper changes the answer | Time, reductions, extensions |
| **Draw chance** | Game results | Seeking or avoiding draws |

Example, replacing the fixed reverse futility margin of `120 * depth`:

```
margin = (a + b * uncertainty) * depth
```

The opening has many moves but steady scores, so it would come out calm. A middlegame with
hanging pieces has scores that swing, so it would come out sharp. Move count alone cannot
tell these apart.

**Depth output**
- Predict the *chance* that a deeper search changes the answer, not an exact depth. A flip
  at depth 12 looks like "never" in data that stops at depth 8.
- Try it in time management first. It runs once per move there, so its cost is irrelevant.
- Inside the search, cap it at one ply more or less, or the tree can explode.
- Needs a separate set of a few hundred thousand positions at depth 10 to 12. Every extra
  ply roughly doubles the time (guess).

**Breadth output**
- Saving one best move per position is not enough: the labels need scores for several
  moves, so this set costs more to generate.

**Risks**
- Outputs compete for the same neurons, so the score could get worse. 512 would help.
- Cheap rivals may do as well: correction history (remember how wrong the network was in
  similar positions) and the gap between the score and plain material.

## 5. Policy layer for move ordering

One set of output weights per move type, reusing the accumulator. Each legal move costs one
multiply-add pass.

- Guess: 10 to 20 ns per move, so 300 to 600 ns for 30 moves. A whole node takes about 600
  ns now, so only use it 4 or more plies from the leaves.
- It has to beat good history tables, which are nearly free and adapt during the game.
- First measure how often the first move tried causes the cutoff. Strong engines manage
  roughly 90%.

## Order of work

1. Add the extra fields to the data generator.
2. Generate 20M+ positions at depth 5, plus the small deep set.
3. Retrain 256 with the game result mixed in, as the new baseline.
4. Add output buckets and SCReLU, one at a time.
5. Add mirroring, then try 512 neurons, then 8 bits.
6. Test offline whether uncertainty and depth can be predicted on new positions, better
   than a simple rule such as "is a capture or check available". Only then touch the search.
7. Policy layer, king buckets and threats.

Search work comes alongside and probably before most of this: LMR based on history, more
pruning near the leaves, better history tables and correction history. The policy,
uncertainty and breadth outputs all build on it.

## Testing rules

- Change one thing per match.
- Rescale a new network by 0.4 as well, or retune the margins, before comparing.
- Check piece values before every match.
- Compare networks trained on the same data, or the data gets the credit.
