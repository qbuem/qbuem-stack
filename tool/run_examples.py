#!/usr/bin/env python3
"""Runs every example and says which do not do what they should.

  tool/run_examples.py build/examples [--jobs 4] [--limit 60] [--only NAME ...] [--logs DIR]

A program has to end by itself with 0, without a report of a sanitizer, and to print what PRINTS says.
A server is started, gets the requests in SERVERS, and has to end with 0 after SIGINT. Those run one
after the other, as they use the same ports. curl has to be there, with HTTP/2.
"""

import argparse
import base64
import concurrent.futures
import json
import os
import pathlib
import re
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time

REPORT = re.compile(r"ERROR: \w+Sanitizer|WARNING: ThreadSanitizer|runtime error:|terminate called|Assertion.*failed")

# Lines that have to be there (regular expressions), for programs that could end with 0 all the same.
PRINTS = {
    "async_sensors_example": [r"nothing lost, everything in order", r"the GPS is back"],
    "backpressure_monitor_example": [r"parse: depth=220 .*saturated=YES", r"parse after reset: depth=0"],
    "canary_example": [],
    "hft_matching": [r"Orders submitted: +80000"],
    "idempotency_slo_example": [r"\[SLO\] p99=15000us", r"\[SLO\] violations=1"],
    "modules_example": [r"ok   long: another question is answered first", r"ok   large: does not hold up a question", r"ok   group: 2 answers and 1 error", r"ok   end: all coroutines have ended"],
    "several_chips_example": [r"ok   200 pictures, no error, although a chip has failed", r"ok   all in order", r"ok   clock: it was done between question and answer"],
    "jobs_example": [r"ok   passes with the third try", r"ok   too much", r"ok   cancelled while it ran", r"ok   no coroutine is left"],
    "message_bus_example": [r"Received 8 events", r"Inventory events received: 2"],
    "pipeline_fanout": [],
    "saga_example": [r"txn=PG-\d+ refund processed"],
    "scatter_gather_example": [r"all arrive, in order"],
    "sensor_fusion_example": [r"ALL OK"],
    "spatial_fusion_example": [r"any_in_box\(150\.\.170, 90\.\.110, z=25\.\.40\): HIT", r"z=28\.\.63\): clear", r"column is empty"],
    "tick_loop_example": [r"fired 3 ticks", r"sim=20 ai\(every 3\)=7 metrics\(every 10\)=2"],
    "detector_example": [r"detector_example MODEL"],
    "fusion_station_example": [r"each reading came out exactly once", r"all is well"],
    "media_server_example": [r"[1-9]\d* pictures taken"],
    "shop_example": [r"ok   %s: %s" % (shape, what) for shape in ("one process", "shared memory", "services") for what in ("150 want the last 100: 100 sold, 50 sold out", "the mail knows all")]
    + [r"ok   shared memory: stock is back", r"ok   services: stock is back", r"ok   without mail: ends"],
    "order_service_example": [r"the core has ended, a new one begins", r"core: [1-9]\d* orders"],
    "perception_example": [r"version 2 is in use", r"an obstacle", r"all is well"],
    "video_station_example": [r'"moving":true', r"[1-9]\d* pictures, 0 lost by the source"],
    "vision_example": [r"500 of 500 frames came exactly once, 0 wrong", r"all is well"],
    "watch_station_example": [r"[1-9]\d* with an answer", r" 0 wrong, 0 out of order", r"all is well"],
    "windowed_action_example": [r"SlidingWindow result count: 3", r"SessionWindow result count: 2",
                                r"\[Session\] user=bob count=3"],
}


class Wrong(Exception):
    pass


def expect(ok, what):
    if not ok:
        raise Wrong(what)


def curl(url, *args, status=200):
    """The body, as bytes."""
    done = subprocess.run(["curl", "-sS", "--max-time", "20", "-w", "\n%{http_code}", *args, url], capture_output=True)
    expect(done.returncode == 0, f"curl {url}: {done.stderr.decode().strip()}")
    body, _, code = done.stdout.rpartition(b"\n")
    expect(int(code) == status, f"{url}: {code.decode()} instead of {status}: {body[:200]!r}")
    return body


def hello_world(_):
    expect(curl("http://127.0.0.1:8080/") == b"Hello from qbuem-stack!\n", "greeting")
    expect(curl("http://127.0.0.1:8080/user/42") == b"User 42\n", "parameter")
    curl("http://127.0.0.1:8080/none", status=404)
    curl("http://127.0.0.1:8080/" + "x" * 101, status=414)


def async_timer(_):
    with concurrent.futures.ThreadPoolExecutor() as pool:
        begin = time.monotonic()
        slow = pool.submit(curl, "http://127.0.0.1:8080/sleep")
        time.sleep(0.2)
        expect(curl("http://127.0.0.1:8080/hello") == b"Hello at once\n", "greeting")
        expect(not slow.done(), "/hello waited for /sleep")
        expect(slow.result() == b"Hello after a second\n", "the slow one")
        expect(time.monotonic() - begin >= 1, "/sleep did not take a second")


def coro_json(_):
    user = json.loads(curl("http://127.0.0.1:8080/user/42"))
    expect(user["user_id"] == "42" and user["status"] == "success", user)
    sent = {"message": 'a "quoted" \n 한글', "name": "you"}
    echo = json.loads(curl("http://127.0.0.1:8080/echo", "-d", json.dumps(sent)))
    expect(echo == {"echo_message": sent["message"], "echo_name": "you", "ok": True}, echo)
    echo = json.loads(curl("http://127.0.0.1:8080/echo", "-d", "{}"))
    expect(echo["echo_name"] == "(anonymous)", echo)
    curl("http://127.0.0.1:8080/echo", "-d", "{no", status=400)


def http2(_):
    for version in ("--http1.1", "--http2-prior-knowledge"):
        expect(curl("http://127.0.0.1:8080/", version) == b"Hello\n", "greeting")
        with tempfile.NamedTemporaryFile() as f:
            f.write(b"x" * 3_000_000)
            f.flush()
            size = curl("http://127.0.0.1:8080/size", version, "-H", "Expect:", "--data-binary", "@" + f.name)
        expect(size == b"3000000 bytes\n", size)
        expect(curl("http://127.0.0.1:8080/ticks?n=2", version) == b"tick 1\ntick 2\n", "ticks")


def grpc(_):
    def text(s):
        message = b"\x0a" + bytes([len(s)]) + s
        return b"\0" + struct.pack(">I", len(message)) + message

    def call(method, *messages):
        with tempfile.NamedTemporaryFile() as f:
            f.write(b"".join(map(text, messages)))
            f.flush()
            return curl(f"http://127.0.0.1:50051/example.Greeter/{method}", "--http2-prior-knowledge", "-H",
                        "Content-Type: application/grpc", "-H", "TE: trailers", "--data-binary", "@" + f.name)

    expect(call("Hello", b"you") == text(b"Hello you"), "Hello")
    expect(call("Letters", b"abc") == text(b"a") + text(b"b") + text(b"c"), "Letters")
    expect(call("Join", b"ab", b"cd") == text(b"abcd"), "Join")
    expect(call("Shout", b"ab", b"cd") == text(b"AB") + text(b"CD"), "Shout")


def echo(_):
    peers = [socket.create_connection(("127.0.0.1", 18080), 5) for _ in range(5)]
    for i, s in enumerate(peers):
        s.sendall(b"%d" % i * 1000)
    for i, s in enumerate(peers):
        got = b""
        while len(got) < 1000:
            part = s.recv(4096)
            expect(part, "connection ended")
            got += part
        expect(got == b"%d" % i * 1000, "echo")
    for s in peers[1:]:  # one stays, and must not keep the program from ending
        s.close()
    return peers[0]


class WebSocket:
    def __init__(self, port):
        self.s = socket.create_connection(("127.0.0.1", port), 10)
        key = base64.b64encode(os.urandom(16)).decode()
        self.s.sendall(f"GET / HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                       f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n".encode())
        self.f = self.s.makefile("rb")
        expect(b" 101 " in self.f.readline(), "no WebSocket")
        while self.f.readline() != b"\r\n":
            pass

    def send(self, opcode, data):
        mask = os.urandom(4)
        self.s.sendall(bytes([0x80 | opcode, 0x80 | len(data)]) + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))

    def read(self):
        first, size = self.f.read(2)
        expect(size < 126, "longer than expected")
        return first & 15, self.f.read(size)


def ws_lobby(process):
    a = WebSocket(9001)
    expect(a.read()[1].startswith(b"welcome, player"), "welcome")
    expect(a.read()[1].endswith(b" joined"), "joined")
    b = WebSocket(9001)
    expect(b.read()[1].startswith(b"welcome, player"), "welcome")
    expect(b.read()[1].endswith(b" joined") and a.read()[1].endswith(b" joined"), "all are told")
    b.send(1, b"hi")
    expect(a.read()[1].endswith(b": hi"), "chat")
    expect(b.read()[1].endswith(b": hi"), "chat")
    b.send(2, b"\1\2")
    expect(b.read() == (2, b"\1\2"), "binary")
    while not (text := b.read()[1]).startswith(b"[tick] players online: 2"):
        expect(text.startswith(b"[tick]"), "the tick of the room")
    process.send_signal(signal.SIGINT)
    while (frame := a.read())[0] != 8:
        pass
    expect(struct.unpack(">H", frame[1][:2])[0] == 1001, "told that the server goes away")
    a.send(8, frame[1][:2])
    b.s.close()  # without an answer


def events(url, *args):
    """Reads server-sent events: until() returns what has come when the text is there."""
    p = subprocess.Popen(["curl", "-sSN", "--max-time", "10", *args, url], stdout=subprocess.PIPE)

    def until(text):
        got = b""
        while text not in got:
            part = p.stdout.readline()
            expect(part, f"{url} ended without {text!r}: {got!r}")
            got += part
        return got
    return p, until


def bearer(token):
    return ("-H", "Authorization: Bearer " + token)


def wait_for(what, seconds=40):
    end = time.monotonic() + seconds
    while not (value := what()):
        expect(time.monotonic() < end, "waited in vain")
        time.sleep(0.2)
    return value


def trading(_):
    api = "http://127.0.0.1:8080/api/v1/"
    trader, admin = bearer("demo-key"), bearer("admin-key")
    curl(api + "orders", status=401)
    listening, until = events(api + "events", *trader)
    until(b"connected")
    order = {"account_id": "ACC001", "symbol": "SAMSUNG", "price": 72000, "quantity": 1, "type": "limit", "side": "buy"}
    done = json.loads(curl(api + "orders", *trader, "-d", json.dumps(order), status=201))
    expect(done["success"], done)
    until(b'"order_id":%d,' % done["order_id"])
    listening.terminate()
    listening.wait()
    one = api + f"orders/{done['order_id']}"
    expect(json.loads(curl(one, *trader))["symbol"] == "SAMSUNG", "the order")
    expect(any(o["order_id"] == done["order_id"] for o in json.loads(curl(api + "orders", *trader))), "the list")
    expect(json.loads(curl(one, *trader, "-X", "DELETE"))["status"] == "cancelled", "cancel")
    curl(one, *trader, "-X", "DELETE", status=409)
    curl(api + "orders/999999", *trader, status=404)
    curl(api + "orders", *trader, "-d", "{}", status=400)
    scale = ("-d", json.dumps({"stage": "risk", "workers": 3}))
    curl(api + "admin/scale", *trader, *scale, status=403)
    curl(api + "admin/scale", *admin, *scale)
    curl(api + "admin/scale", *admin, "-d", json.dumps({"stage": "risk", "workers": 1_000_000_000}), status=400)
    curl(api + "admin/hotswap", *admin, "-d", '{"stage":"persist","mode":"fast"}')
    curl(api + "admin/toggle", *admin, "-d", '{"stage":"enrich2","enabled":false}')
    order["price"] = 72100
    expect(json.loads(curl(api + "orders", *trader, "-d", json.dumps(order), status=201))["success"], "after the changes")
    expect(json.loads(curl(api + "stats", *trader))["dyn_stages"] == 3, "stats")
    still_there, until = events(api + "events", *trader)  # must not keep the server from ending
    until(b"connected")
    return still_there


def game(_):
    api = "http://127.0.0.1:8080/api/v1/"
    ann, ben, admin = bearer("game-key-ann"), bearer("game-key-ben"), bearer("game-key-admin")
    curl("http://127.0.0.1:8080/health")
    curl(api + "rooms", "-d", '{"room_name":"x"}', status=401)
    room = json.loads(curl(api + "rooms", *ann, "-d", '{"room_name":"x"}', status=201))["room_id"]
    here = api + f"rooms/{room}"
    expect(json.loads(curl(here + "/join", *ben, "-X", "POST"))["phase"] == "playing", "the game begins")
    watching, until = events(here + "/events")
    until(b"connected")
    hit = ("-d", '{"action":"attack","power":10}')
    for turn in range(10):
        event = json.loads(curl(here + "/action", *(ben if turn % 2 else ann), *hit))
        expect(event["damage"] > 0, event)
        if event["game_over"]:
            break
    expect(event["game_over"] and event["winner"] == "ann", event)
    until(b"game_over")
    watching.wait()
    expect(json.loads(curl(here))["phase"] == "finished", "the room")
    wait_for(lambda: any(p["player_id"] == "ann" and p["wins"] == 1 for p in json.loads(curl(api + "leaderboard"))), 10)
    scale = ("-d", '{"stage":"apply","workers":3}')
    curl(api + "admin/scale", *ann, *scale, status=403)
    curl(api + "admin/scale", *admin, *scale)
    curl(api + "admin/toggle", *admin, "-d", '{"stage":"replay","enabled":false}')
    curl(api + "admin/toggle", *admin, "-d", '{"stage":"none","enabled":false}', status=404)


def video(_):
    here = "http://127.0.0.1:8080/video/"
    expect(b"/video/stream" in curl("http://127.0.0.1:8080/"), "the page")
    names = {c["name"]: c for c in json.loads(curl(here + "controls"))}
    expect(names["picture.light.brightness"]["value"] == 0, names)
    put = ("-X", "PUT", "-d")
    curl(here + "controls/picture.light.brightness", *put, "0.5", status=204)
    curl(here + "controls/picture.light.brightness", *put, "5", status=400)
    curl(here + "controls/picture.nothing", *put, "5", status=404)
    names = {c["name"]: c for c in json.loads(curl(here + "controls"))}
    expect(names["picture.light.brightness"]["value"] == 0.5, names)
    picture = curl(here + "snapshot")
    expect(picture[:2] == b"\xff\xd8" and picture[-2:] == b"\xff\xd9", "a JPEG picture")
    curl(here + "controls/stream.quality", *put, "10", status=204)
    time.sleep(0.2)
    expect(len(curl(here + "snapshot")) < len(picture), "less quality is smaller")
    p = subprocess.run(["curl", "-sSN", "--max-time", "1", here + "stream"], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, check=False)
    expect(p.stdout.count(b"Content-Type: image/jpeg") >= 5, "the stream")


def media(_):
    here = "http://127.0.0.1:8080/live/"
    expect(b"VideoDecoder" in curl(here), "the player")
    for _ in range(3):  # each one comes and goes
        p = subprocess.run(["curl", "-sSN", "--max-time", "1", here + "mjpeg"], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, check=False)
        expect(p.stdout.count(b"Content-Type: image/jpeg") >= 5, "pictures")
    time.sleep(0.5)
    now = json.loads(curl(here + "profiles"))
    expect(now["viewers"] == 0 and any(p["pictures"] > 0 for p in now["profiles"]), now)
    controls = "http://127.0.0.1:8080/video/controls/live."
    curl(controls + "mjpeg.most_viewers", "-X", "PUT", "-d", "0", status=204)
    curl(here + "mjpeg", status=503)


def watch(_):
    here = "http://127.0.0.1:8080/"
    for on in "0", "1":
        curl(here + "video/controls/station.draw", "-X", "PUT", "-d", on, status=204)
        p = subprocess.run(["curl", "-sSN", "--max-time", "1", here + "live/mjpeg"], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, check=False)
        expect(p.stdout.count(b"Content-Type: image/jpeg") >= 5, "pictures")
    curl(here + "video/controls/recorder.trigger", "-X", "PUT", "-d", "1", status=204)
    time.sleep(1)


# Name: port, what is asked, whether the program ends by itself.
def orders(_):
    url = "http://127.0.0.1:8080"
    order = ("-d", '{"item":"tea","quantity":3}')
    first = json.loads(curl(url + "/orders", *order, status=201))
    expect(first["price"] == 13.5 and first["number"] == 1, first)
    curl(url + "/orders", "-d", '{"item":"gold","quantity":3}', status=422)
    curl(url + "/orders", "-d", "no", status=400)
    curl(url + "/orders", status=405)
    expect(curl(url + "/price/coffee") == b"7.00", "price")
    curl(url + "/price/gold", status=404)
    live, until = events(url + "/live")
    until(b'"orders":1')
    with concurrent.futures.ThreadPoolExecutor(8) as pool:
        got = [json.loads(b) for b in pool.map(lambda _i: curl(url + "/orders", *order, status=201), range(40))]
    expect(sorted(r["number"] for r in got) == list(range(2, 42)), "each order once")
    until(b'"orders":41')
    os.kill(first["core"], signal.SIGKILL)
    after = json.loads(curl(url + "/orders", *order, status=201))  # goes to the new one, and waits for it
    expect(after["core"] != first["core"] and after["number"] == 1, after)
    until(b'"core":%d' % after["core"])  # the same connection
    return live


SERVERS = {
    "async_timer": (8080, async_timer, False),
    "coro_json": (8080, coro_json, False),
    "game_server": (8080, game, False),
    "grpc_example": (50051, grpc, False),
    "hello_world": (8080, hello_world, False),
    "http2_server_example": (8080, http2, False),
    "media_server_example": (8080, media, False),
    "order_service_example": (8080, orders, False),
    "tcp_echo_server": (18080, echo, True),
    "trading_platform": (8080, trading, False),
    "video_station_example": (8080, video, False),
    "watch_station_example": (8080, watch, False),
    "ws_game_server": (9001, ws_lobby, False),
}


def wait_for_port(port, process):
    end = time.monotonic() + 30
    while True:
        expect(process.poll() is None, "ended at once")
        try:
            socket.create_connection(("127.0.0.1", port), 1).close()
            return
        except OSError:
            expect(time.monotonic() < end, f"nobody listens on port {port}")
            time.sleep(0.05)


def run(program, limit):
    """What was wrong, how long it took, and what was printed."""
    begin = time.monotonic()
    wrong = None
    with tempfile.TemporaryDirectory() as place, tempfile.TemporaryFile() as out:
        process = subprocess.Popen([program], cwd=place, stdin=subprocess.DEVNULL, stdout=out, stderr=subprocess.STDOUT)
        try:
            keep = None
            if program.name in SERVERS:
                port, ask, ends = SERVERS[program.name]
                wait_for_port(port, process)
                keep = ask(process)
                if not ends and process.poll() is None:
                    process.send_signal(signal.SIGINT)
            status = process.wait(limit)
            del keep
            if status != 0:
                wrong = f"ended with {status}"
        except subprocess.TimeoutExpired:
            wrong = f"still running after {limit} s"
        except Exception as e:  # pylint: disable=broad-except
            wrong = f"{type(e).__name__}: {e}"
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
        out.seek(0)
        text = out.read().decode(errors="replace")
    if found := REPORT.search(text):
        wrong = f"{found.group(0)} ({wrong or 'ended with 0'})"
    for line in PRINTS.get(program.name, []):
        if wrong is None and not re.search(line, text):
            wrong = f"has not printed {line!r}"
    return wrong, time.monotonic() - begin, text


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("directory", type=pathlib.Path)
    p.add_argument("--jobs", type=int, default=2)
    p.add_argument("--limit", type=float, default=60, help="seconds that a program may take")
    p.add_argument("--only", nargs="+", default=[])
    p.add_argument("--logs", type=pathlib.Path, help="where to put what they print")
    args = p.parse_args()

    programs = sorted(f.resolve() for f in args.directory.iterdir()
                      if f.is_file() and os.access(f, os.X_OK) and not f.suffix)
    if args.only:
        programs = [f for f in programs if f.name in args.only]
    names = {f.name for f in programs}
    if not programs or (missing := set(args.only) - names):
        sys.exit(f"not there: {', '.join(missing) if programs else args.directory}")
    if not args.only and (unknown := (PRINTS.keys() | SERVERS.keys()) - names):
        sys.exit(f"in the list, but not built: {', '.join(sorted(unknown))}")
    if args.logs:
        args.logs.mkdir(parents=True, exist_ok=True)

    failed = []

    def one(program):
        wrong, seconds, text = run(program, args.limit)
        if args.logs:
            (args.logs / f"{program.name}.log").write_text(text)
        print(f"{'FAILED' if wrong else 'ok':7}{program.name:40}{seconds:6.1f} s  {wrong or ''}", flush=True)
        if wrong:
            failed.append(program.name)
            print("\n".join("    | " + line for line in text.splitlines()[-60:]), flush=True)

    servers = [f for f in programs if f.name in SERVERS]
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        tasks = [pool.submit(lambda: [one(f) for f in servers])]
        tasks += [pool.submit(one, f) for f in programs if f.name not in SERVERS]
        for t in tasks:
            t.result()
    print(f"{len(programs) - len(failed)} of {len(programs)} examples do what they should")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
