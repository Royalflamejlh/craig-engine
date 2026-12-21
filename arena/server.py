"""Run with python3 arena/server.py and visit http://127.0.0.1:8765."""
import asyncio
import json
import shlex
import uuid
from datetime import date
import threading
import time
from contextlib import AsyncExitStack
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

import chess
import chess.engine
import chess.svg
import chess.pgn

ROOT = Path(__file__).resolve().parents[1]
ENGINES = {"Craig": ROOT / "src/craig.engine", "Luke": ROOT.parent / "LukeChessAwesome/Chessbot/chess"}
CLOCKS = {"1+0": (60, 0), "3+2": (180, 2), "5+0": (300, 0), "10+5": (600, 5)}
URL = "http://127.0.0.1:8765"
loop = asyncio.new_event_loop()


class Match:
    def __init__(self):
        self.task = None
        self.reset("Craig", CLOCKS["3+2"])

    def reset(self, white, clock):
        self.players = [white, next(name for name in ENGINES if name != white)]
        self.seconds, self.increment = clock
        self.id = uuid.uuid4().hex
        self.result = "*"
        self.positions = []
        self.profiles = {name: {"path": str(path), "args": "", "options": {"UseNNUE": False} if name == "Craig" else {}} for name, path in ENGINES.items()}
        self.remaining = [self.seconds] * 2
        self.board = chess.Board()
        self.moves = []
        self.since = None
        self.status = "Ready"
        self.draw_board()

    def draw_board(self):
        self.positions.append(self.board.fen())
        self.svg = chess.svg.board(self.board, lastmove=self.board.peek() if self.moves else None,
                                   check=self.board.king(self.board.turn) if self.board.is_check() else None,
                                   colors={"square light": "#e3e9dc", "square dark": "#7e9d87",
                                           "margin": "#202c29"})

    def clocks(self):
        values = self.remaining.copy()
        if self.since is not None:
            values[int(not self.board.turn)] -= time.monotonic() - self.since
        return [max(0, x) for x in values]

    async def request(self, action, options):
        running = self.task is not None and not self.task.done()
        if action == "start":
            if running:
                raise ValueError("A game is in progress.")
            clock = CLOCKS.get(options["clock"])
            if clock is None:
                clock = (options["seconds"], options["increment"])
                if (type(clock[0]) is not int or type(clock[1]) not in (int, float)
                        or not (1 <= clock[0] <= 86400 and 0 <= clock[1] <= 3600)):
                    raise ValueError("Invalid time control")
            profiles = options.get("profiles", self.profiles)
            for name in ENGINES:
                profile = profiles[name]
                if not Path(profile["path"]).is_absolute() or not isinstance(profile["options"], dict):
                    raise ValueError("Invalid engine settings")
                shlex.split(profile["args"])
            self.reset(options["white"], clock)
            self.profiles = profiles
            self.status = "Starting"
            self.task = asyncio.create_task(self.play(options["draws"]))
        elif action == "stop" and running:
            self.task.cancel()
            await asyncio.gather(self.task, return_exceptions=True)
            self.status = "Stopped"
        if action == "review":
            ply = options["ply"]
            if options["id"] != self.id or not 0 <= ply <= len(self.moves):
                raise ValueError("Unknown position")
            return {"svg": chess.svg.board(chess.Board(self.positions[ply]), colors={"square light":"#e3e9dc","square dark":"#7e9d87","margin":"#202c29"})}
        if action == "pgn":
            game = chess.pgn.Game.from_board(self.board)
            game.headers.update(Event="Engine match", Site="Local", Date=date.today().strftime("%Y.%m.%d"),
                                White=self.players[0], Black=self.players[1], Result=self.result,
                                TimeControl=f"{self.seconds}+{self.increment}")
            return {"pgn": str(game)}
        return dict(id=self.id, profiles=self.profiles, positions=self.positions.copy(), players=self.players, clocks=self.clocks(), moves=self.moves.copy(),
                    svg=self.svg, status=self.status, running=self.task is not None and not self.task.done())

    async def play(self, claim):
        try:
            async with AsyncExitStack() as stack:
                engines = []
                for name in self.players:
                    profile = self.profiles[name]
                    transport, engine = await chess.engine.popen_uci([profile["path"], *shlex.split(profile["args"])])
                    stack.callback(transport.close)
                    await engine.configure(profile["options"])
                    engines.append(engine)
                self.status = "Playing"
                while True:
                    outcome = self.board.outcome(claim_draw=claim)
                    if outcome:
                        self.result = outcome.result()
                        self.status = outcome.result() + " · " + outcome.termination.name.lower().replace("_", " ")
                        break
                    idx = int(not self.board.turn)
                    limit = chess.engine.Limit(white_clock=self.remaining[0], black_clock=self.remaining[1],
                                               white_inc=self.increment, black_inc=self.increment)
                    self.since = time.monotonic()
                    try:
                        reply = await asyncio.wait_for(engines[idx].play(self.board, limit), self.remaining[idx])
                    except asyncio.TimeoutError:
                        reply = None
                    finally:
                        self.remaining = self.clocks()
                        self.since = None
                    if reply is None or self.remaining[idx] <= 0:
                        draw = self.board.has_insufficient_material(not self.board.turn)
                        self.result = "1/2-1/2" if draw else ("0-1" if idx == 0 else "1-0")
                        self.status = "Draw on time" if draw else self.players[1-idx] + " wins on time"
                        break
                    if reply.move not in self.board.legal_moves:
                        self.result = "0-1" if idx == 0 else "1-0"
                        self.status = self.players[1-idx] + " wins · illegal move"
                        break
                    self.moves.append(self.board.san(reply.move))
                    self.board.push(reply.move)
                    self.remaining[idx] += self.increment
                    self.draw_board()
        except Exception as exc:
            self.status = f"Engine error · {exc}"


match = Match()


class Handler(BaseHTTPRequestHandler):
    def send(self, content, mime):
        self.send_response(200)
        self.send_header("Content-Type", mime)
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(content)

    def api(self, action, options):
        result = asyncio.run_coroutine_threadsafe(match.request(action, options), loop).result()
        self.send(json.dumps(result).encode(), "application/json")

    def do_GET(self):
        if self.path == "/":
            self.send(Path(__file__).with_name("index.html").read_bytes(), "text/html; charset=utf-8")
        elif self.path == "/state":
            self.api("state", {})
        else:
            self.send_error(404)

    def do_POST(self):
        if self.headers.get("Origin") != URL or self.headers.get("Host") != "127.0.0.1:8765":
            return self.send_error(403)
        try:
            if self.path not in ("/start", "/stop", "/review", "/pgn"):
                return self.send_error(404)
            length = int(self.headers.get("Content-Length", 0))
            if not 0 < length <= 16384:
                raise ValueError()
            o = json.loads(self.rfile.read(length))
            if self.path == "/start" and (o["white"] not in ENGINES or o["clock"] not in (*CLOCKS, "custom")
                                         or type(o["draws"]) is not bool):
                raise ValueError()
            self.api(self.path[1:], o)
        except (ValueError, KeyError, TypeError):
            self.send_error(400)

    def log_message(self, *args):
        pass


if __name__ == "__main__":
    server = ThreadingHTTPServer(("127.0.0.1", 8765), Handler)
    threading.Thread(target=loop.run_forever, daemon=True).start()
    print(URL, flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        asyncio.run_coroutine_threadsafe(match.request("stop", {}), loop).result()
        server.server_close()
