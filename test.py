"""Engine matches (through fastchess) and puzzle suites. See the README for examples."""
import argparse
import asyncio
import logging
import os
import random
import re
import shutil
import signal
import subprocess
import sys
import threading
import time
import urllib.request
import warnings
import zipfile
from collections import Counter
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.abspath(__file__))
BOOK_URL = 'https://github.com/official-stockfish/books/raw/master/8moves_v3.pgn.zip'
FASTCHESS_URL = 'https://github.com/Disservin/fastchess.git'
COMMANDS = ('match', 'puzzles', 'strip-cr')
# What fastchess reports, and how the summary calls it
FAILURES = {'loses on time': 'time losses', 'illegal move': 'illegal moves',
            'disconnects': 'disconnects', 'connection stalls': 'stalls'}


# --- Engines ---

def performance_cores():
    """Games on efficiency cores or shared cores would skew the timing."""
    try:
        out = subprocess.run(['sysctl', '-n', 'hw.perflevel0.physicalcpu'],
                             capture_output=True, text=True)
        return int(out.stdout)
    except (OSError, ValueError):
        return max(1, (os.cpu_count() or 2) // 2)


def warn_if_busy(cores):
    load = os.getloadavg()[0] if hasattr(os, 'getloadavg') else 0
    if load > cores / 2:
        print(f'WARNING: the load average is {load:.1f} with {cores} performance cores. '
              'Other work can cause time losses and skew results.', file=sys.stderr)


def find_engine(name):
    """A path, or the name of a program on PATH such as stockfish."""
    path = os.path.abspath(name) if os.path.isfile(name) else shutil.which(name)
    if path is None or not os.access(path, os.X_OK):
        sys.exit(f'error: {name}: no such engine, or it is not executable')
    return os.path.abspath(path)


def engine_names(paths):
    names = [os.path.splitext(os.path.basename(p))[0] for p in paths]
    return [n if names.count(n) == 1 else f'{n}-{i}' for i, n in enumerate(names, 1)]


def engine_command(path, strip):
    return [sys.executable, os.path.abspath(__file__), 'strip-cr', path] if strip else [path]


def strip_cr(path):
    """Become the engine, with a child process removing the CRs from its output.
    The engine keeps this pid, so killing it works as if there were no filter."""
    read_end, write_end = os.pipe()
    if os.fork() == 0:
        signal.signal(signal.SIGINT, signal.SIG_IGN)
        os.close(write_end)
        os.close(0)
        try:
            while data := os.read(read_end, 65536):
                data = data.replace(b'\r', b'')
                while data:
                    data = data[os.write(1, data):]
        except OSError:
            pass
        os._exit(0)
    os.dup2(write_end, 1)
    os.execv(path, [path])


def start_engine(path, strip, hash_mb=None):
    """Start an engine, or exit with an error if it does not complete the UCI handshake."""
    import chess.engine
    try:
        engine = chess.engine.SimpleEngine.popen_uci(engine_command(path, strip), setpgrp=True)
    except asyncio.TimeoutError:
        sys.exit(f'error: {path}: no answer to "uci"')
    except (OSError, chess.engine.EngineError) as error:
        sys.exit(f'error: {path}: failed to start: {error}')
    if hash_mb and 'Hash' in engine.options:
        engine.configure({'Hash': hash_mb})
    return engine


# --- Matches ---

def get_tools(test_dir):
    """Return the fastchess binary and the opening book, fetching what is missing."""
    book = os.path.join(test_dir, '8moves_v3.pgn')
    fastchess_dir = os.path.join(test_dir, 'fastchess')
    fastchess = os.path.join(fastchess_dir, 'fastchess')

    if not os.path.exists(book):
        os.makedirs(test_dir, exist_ok=True)
        print('Downloading 8moves_v3.pgn.zip...')
        urllib.request.urlretrieve(BOOK_URL, book + '.zip')
        with zipfile.ZipFile(book + '.zip') as archive:
            archive.extract('8moves_v3.pgn', test_dir)
    if not os.path.exists(fastchess):
        if not os.path.exists(fastchess_dir):
            print('Cloning fastchess...')
            subprocess.run(['git', 'clone', FASTCHESS_URL, fastchess_dir], check=True)
        print('Building fastchess...')
        subprocess.run(['make', '-j'], cwd=fastchess_dir, check=True)
    return fastchess, book


def check_match_engines(args, paths):
    """Fail before the match rather than during it. Returns the options of each engine."""
    options = []
    for path in paths:
        engine = start_engine(path, args.strip_cr)
        options.append(dict(engine.options))
        engine.close()
    if args.elo is not None:
        elo = options[1].get('UCI_Elo')
        if elo is None:
            sys.exit(f'error: {args.engine2} has no UCI_Elo option')
        if not elo.min <= args.elo <= elo.max:
            sys.exit(f'error: --elo must be from {elo.min} to {elo.max} for {args.engine2}')
    sizes = [o['Hash'].default if 'Hash' in o else None for o in options]
    if not args.hash and sizes[0] != sizes[1]:
        print(f'Note: default hash sizes differ ({sizes[0]} and {sizes[1]} MB), --hash sets both')
    return options


def follow_match(output, names, score, failures):
    """Pass on the output of fastchess while counting results and failures. The PGN does
    not always say how a game failed, these lines do."""
    for line in output:
        print(line, end='', flush=True)
        game = re.match(r'Finished game \d+ \((.*)\): (1-0|0-1|1/2-1/2) \{(.*)\}', line)
        if not game:
            continue
        pair, result, reason = game.groups()
        white = 0 if pair == f'{names[0]} vs {names[1]}' else 1
        loser = white if result == '0-1' else 1 - white
        score['draws' if result == '1/2-1/2' else 'losses' if loser == 0 else 'wins'] += 1
        for text, kind in FAILURES.items():
            if text in reason:
                failures[loser][kind] += 1


def run_match(args):
    if args.games is not None and (args.games < 2 or args.games % 2):
        sys.exit('error: --games must be even, each opening is played with both colours')
    paths = [find_engine(args.engine1), find_engine(args.engine2)]
    names = engine_names(paths)
    if args.elo is not None:
        names[1] += f'-{args.elo}'
    options = check_match_engines(args, paths)
    fastchess, book = get_tools(args.test_dir)

    pgn = os.path.abspath(args.pgn or os.path.join(
        ROOT, 'test', 'results', f'{time.strftime("%Y%m%d-%H%M%S")}-{names[0]}-{names[1]}.pgn'))
    if os.path.exists(pgn):
        sys.exit(f'error: {pgn} already exists')
    os.makedirs(os.path.dirname(pgn), exist_ok=True)
    seed = args.seed if args.seed is not None else random.randrange(1, 2**31)

    command = [fastchess]
    for i, path in enumerate(paths):
        cmd, *rest = engine_command(path, args.strip_cr)
        command += ['-engine', f'cmd={cmd}', f'name={names[i]}']
        if rest:
            command.append('args=' + ' '.join(f'"{arg}"' for arg in rest))
        if args.hash and 'Hash' in options[i]:
            command.append(f'option.Hash={args.hash}')
        if i == 1 and args.elo is not None:
            command += ['option.UCI_LimitStrength=true', f'option.UCI_Elo={args.elo}']
    command += [
        '-each', f'tc={args.tc}',
        '-rounds', str(args.games // 2 if args.games else 15000),
        '-repeat',
        '-concurrency', str(args.concurrency),
        '-recover',
        '-openings', f'file={book}', 'format=pgn', 'order=random',
        '-srand', str(seed),
        '-pgnout', f'file={pgn}',
        '-config', f'outname={os.path.splitext(pgn)[0]}.json',
    ]
    if not args.games:
        command += ['-sprt', f'elo0={args.sprt[0]:g}', f'elo1={args.sprt[1]:g}',
                    'alpha=0.05', 'beta=0.05']

    warn_if_busy(performance_cores())
    print(f'{names[0]} vs {names[1]}, tc={args.tc}, concurrency {args.concurrency}, '
          f'opening seed {seed}', flush=True)

    # Its own process group, so that nothing can outlive this script. Keeping SIGPIPE
    # ignored stops fastchess from dying when it writes to an engine that has crashed.
    process = subprocess.Popen(command, start_new_session=True, restore_signals=False,
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                               text=True, errors='replace')

    def kill_all():
        try:
            os.killpg(process.pid, signal.SIGKILL)
        except (ProcessLookupError, PermissionError):
            pass

    score = Counter()
    failures = [Counter(), Counter()]
    interrupted = False
    deadline = threading.Timer(10, kill_all)
    try:
        follow_match(process.stdout, names, score, failures)
    except KeyboardInterrupt:
        interrupted = True
        print('\nInterrupted, stopping fastchess...', flush=True)
        process.send_signal(signal.SIGINT)
        deadline.start()
        follow_match(process.stdout, names, score, failures)
    finally:
        # fastchess closes its output only when it exits
        try:
            process.wait(10)
        except subprocess.TimeoutExpired:
            pass
        deadline.cancel()
        kill_all()
        process.wait()

    games = sum(score.values())
    print(f'\n=== {names[0]} vs {names[1]}: {games} games finished ===')
    print(f'Score: +{score["wins"]} ={score["draws"]} -{score["losses"]}')
    for name, counts in zip(names, failures):
        print(f'{name}: ' + ', '.join(f'{counts[kind]} {kind}' for kind in FAILURES.values()))
    if any(failures):
        print('WARNING: the score includes games lost through these failures')
    print(f'Opening seed: {seed}\nGames: {pgn if games else "none"}')
    if interrupted:
        sys.exit(130)
    if process.returncode or (args.games and games < args.games):
        sys.exit(f'error: fastchess stopped early (exit code {process.returncode})')


# --- Puzzles ---

def load_puzzles(path):
    import chess
    puzzles = []
    try:
        lines = open(path, encoding='utf-8').read().splitlines()
    except OSError as error:
        sys.exit(f'error: {error}')
    for number, line in enumerate(lines, 1):
        # ERET separates some moves with commas, python-chess only accepts spaces
        line = re.sub(r'\b[ab]m [^;"]*;', lambda m: m[0].replace(',', ' '), line.strip())
        if not line:
            continue
        board = chess.Board()
        try:
            answer = board.set_epd(line)
        except ValueError as error:
            sys.exit(f'error: {path}:{number}: {error}')
        if not (answer.get('bm') or answer.get('am')):
            sys.exit(f'error: {path}:{number}: no bm or am move')
        name = str(answer.get('id', f'line {number}')).split(' - ')[0]
        puzzles.append((name, board, answer.get('bm'), answer.get('am', [])))
    if not puzzles:
        sys.exit(f'error: {path}: no positions')
    return puzzles


def run_puzzles(args):
    import chess.engine
    puzzles = load_puzzles(args.epd)
    paths = [find_engine(e) for e in args.engines]
    names = engine_names(paths)
    limit = chess.engine.Limit(depth=args.depth) if args.depth else chess.engine.Limit(time=args.time)
    workers = min(args.concurrency, len(puzzles))
    if not args.depth:
        warn_if_busy(performance_cores())

    engines = []
    results = [None] * len(puzzles)
    errors = []
    stop = threading.Event()

    def kill_engines():
        stop.set()
        for group in engines:
            for engine in group:
                engine.close()

    def work(worker):
        for i in range(worker, len(puzzles), workers):
            _, board, best, avoid = puzzles[i]
            row = [None] * len(paths)
            turn = (i // workers) % len(paths)
            for e in [*range(turn, len(paths)), *range(turn)]:
                if stop.is_set():
                    return
                try:
                    # A new game value makes python-chess send ucinewgame
                    played = engines[worker][e].play(board, limit, game=i,
                                                     info=chess.engine.INFO_ALL)
                except (chess.engine.EngineError, asyncio.TimeoutError) as error:
                    if not stop.is_set():
                        errors.append(f'{paths[e]}: failed on {puzzles[i][0]}: '
                                      f'{str(error) or "no answer in time"}')
                        stop.set()
                    return
                solved = (best is None or played.move in best) and played.move not in avoid
                row[e] = (solved, played.info.get('depth', 0), played.info.get('nodes', 0))
            results[i] = row

    try:
        for _ in range(workers):
            engines.append([])
            for path in paths:
                engines[-1].append(start_engine(path, args.strip_cr, args.hash))
        with ThreadPoolExecutor(workers) as pool:
            futures = [pool.submit(work, w) for w in range(workers)]
            try:
                while not stop.wait(0.2) and not all(f.done() for f in futures):
                    pass
            finally:
                kill_engines()
            for future in futures:
                future.result()
    finally:
        kill_engines()
    if errors:
        sys.exit(f'error: {errors[0]}')

    setting = f'depth {args.depth}' if args.depth else f'{args.time:g} s'
    print(f'{os.path.basename(args.epd)}: {len(puzzles)} positions, {setting} each')
    solved = [{i for i, row in enumerate(results) if row[e][0]} for e in range(len(paths))]
    for e, name in enumerate(names):
        depth = sum(row[e][1] for row in results) / len(results)
        nodes = sum(row[e][2] for row in results)
        print(f'{name}: solved {len(solved[e])}, average depth {depth:.1f}, nodes {nodes}')
    for e in range(1, len(paths)):
        for label, ids in (('gained', solved[e] - solved[0]), ('lost', solved[0] - solved[e])):
            print(f'{names[e]} {label} {len(ids)}: '
                  + ', '.join(puzzles[i][0] for i in sorted(ids)))


# --- Command line ---

def positive(kind):
    def parse(text):
        value = kind(text)
        if value <= 0:
            raise argparse.ArgumentTypeError('must be positive')
        return value
    return parse


def parse_args(argv):
    # "test.py engine1 engine2" is short for "test.py match engine1 engine2"
    if argv and argv[0] not in COMMANDS and not argv[0].startswith('-'):
        argv = ['match', *argv]
    shared = argparse.ArgumentParser(add_help=False)
    shared.add_argument('--concurrency', type=positive(int), default=performance_cores(),
                        help='games or searches at once (default: performance cores, %(default)s)')
    shared.add_argument('--hash', type=positive(int), metavar='MB', help='hash size for every engine')
    shared.add_argument('--strip-cr', action='store_true',
                        help="remove carriage returns from the engines' output")
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest='command', required=True)

    match = commands.add_parser('match', parents=[shared], help='play engine1 against engine2')
    match.add_argument('engine1')
    match.add_argument('engine2', help='a path, or a program such as stockfish')
    match.add_argument('--games', type=int, help='play this many games instead of an SPRT')
    match.add_argument('--sprt', type=float, nargs=2, default=(0, 5), metavar=('ELO0', 'ELO1'))
    match.add_argument('--tc', default='8+0.08', help='seconds+increment (default: %(default)s)')
    match.add_argument('--elo', type=int, help='limit engine2 with UCI_Elo')
    match.add_argument('--seed', type=int, help='opening order (default: random, printed)')
    match.add_argument('--pgn', help='output file (default: a new file in test/results)')
    match.add_argument('--test-dir', default=os.path.join(ROOT, 'test'),
                       help='where fastchess and the opening book are (default: %(default)s)')

    puzzles = commands.add_parser('puzzles', parents=[shared], help='solve an EPD file')
    puzzles.add_argument('epd')
    puzzles.add_argument('engines', nargs='+', help='the first one is the baseline')
    limit = puzzles.add_mutually_exclusive_group()
    limit.add_argument('--time', type=positive(float), default=0.5,
                       help='seconds per position (default: %(default)s)')
    limit.add_argument('--depth', type=positive(int), help='fixed depth, for repeatable results')
    return parser.parse_args(argv)


def main():
    if len(sys.argv) == 3 and sys.argv[1] == 'strip-cr':  # Internal, see engine_command
        strip_cr(sys.argv[2])
    args = parse_args(sys.argv[1:])

    def interrupt(*_):
        raise KeyboardInterrupt
    for name in ('SIGTERM', 'SIGHUP'):
        if hasattr(signal, name):
            signal.signal(getattr(signal, name), interrupt)
    # Failures are reported below, python-chess would add its own noise to them
    logging.getLogger('chess.engine').setLevel(logging.CRITICAL)
    logging.getLogger('asyncio').setLevel(logging.CRITICAL)
    warnings.filterwarnings('ignore', category=RuntimeWarning, module='chess')
    try:
        run_match(args) if args.command == 'match' else run_puzzles(args)
    except KeyboardInterrupt:
        sys.exit(130)
    finally:
        # python-chess closes engines in the background, do not leave any behind
        if shutil.which('pkill'):
            subprocess.run(['pkill', '-KILL', '-P', str(os.getpid())])


if __name__ == '__main__':
    main()
