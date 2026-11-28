# Craig Engine
This is a chess engine program that I have been working on for a while in a competition with a friend. It implements the [UCI interface](https://gist.github.com/DOBRO/2592c6dad754ba67e6dcaec8c90165bf) and can be used with most chess GUIs.

## Features
- Bitboard representation
- Move generation
- Move pruning and Sorting
- Evaluation function
- NNUE evaluation ((768→128)x2 network with an incrementally updated accumulator)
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

Training a new network:
```
# 1. Generate training data (repeat with different seeds/files, in a directory
#    with no craig.nnue so labels come from the search you intend to distill)
./craig.engine datagen <positions> <depth> <seed> <outfile>

# 2. Train (pure numpy, no GPU needed)
python3 trainer/train_nnue.py train --data 'shard_*.txt' --out craig.nnue

# 3. Optionally embed the network into the binary and rebuild
python3 trainer/train_nnue.py embed --net craig.nnue --out src/nnue/nnue_net.c
cd src && make l_release
```

## Acknowledgements
Shout out to the [Chess Programming WIKI](https://chessprogramming.org/)
