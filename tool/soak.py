#!/usr/bin/env python3
"""Lets a server and three clients work for hours, kills some of them on the way, and judges: `tool/soak.py BUILD [--hours 1]`.

The programs are tests/whole/soak.cpp. Client "steady" is never killed, so that what grows in it is seen. Every --kill-every seconds one
of these happens: a client gets SIGKILL, the server gets SIGKILL, the server stands still for some seconds (SIGSTOP), the server is
asked to end (SIGTERM) and has to do so with exit code 0. Then all must work again within 15 seconds, over each way.

An error: any wrong answer, an exit code that is not 0, a way that does not come back, more files, or a heap that keeps growing.
All that the programs print goes to --out, one JSON object per line. Exit code 0 if all is well.
"""
import argparse
import json
import os
import pathlib
import random
import signal
import statistics
import subprocess
import sys
import threading
import time

WAYS = ("shm", "unix", "tcp", "http", "ws", "jobs", "call", "ticks")


class Program:
    def __init__(self, role, args, out):
        self.role, self.args, self.out = role, args, out
        self.lines, self.errors, self.process = [], [], None
        self.start()

    def start(self):
        kind = "server" if self.role == "server" else "client"
        self.process = subprocess.Popen([self.args[0], kind, *self.args[1:]], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        self.begun = time.time()
        for pipe, hear in ((self.process.stdout, self.hear), (self.process.stderr, self.hear_error)):
            threading.Thread(target=lambda p=pipe, h=hear: [h(line) for line in p], daemon=True).start()

    def hear(self, line):
        try:
            said = json.loads(line)
        except ValueError:
            return  # cut off by SIGKILL
        said.update(t=time.time(), who=self.role, pid=self.process.pid)
        self.lines.append(said)
        self.out.write(json.dumps(said) + "\n")

    def hear_error(self, line):
        self.errors.append(line.strip())
        print(f"  {self.role}: {line.strip()}", flush=True)

    def end(self, how, limit=30):
        self.process.send_signal(how)
        try:
            return self.process.wait(limit)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()
            return "does not end"


def grows(values):
    """Bytes from the median of the second quarter to that of the last one. The first quarter is for warming up."""
    n = len(values) // 4
    return 0 if n < 3 else statistics.median(values[-n:]) - statistics.median(values[n:2 * n])


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("build")
    p.add_argument("--hours", type=float, default=1)
    p.add_argument("--kill-every", type=float, default=60, help="seconds; 0: never")
    p.add_argument("--port", type=int, default=28100)
    p.add_argument("--out", default="soak.jsonl")
    p.add_argument("--seed", type=int, default=1)
    a = p.parse_args()
    luck = random.Random(a.seed)
    exe = str(pathlib.Path(a.build, "tests", "qbuem_soak").resolve())
    args = [exe, f"soak{os.getpid()}", str(a.port), str(a.port + 1)]
    bad, done = [], {}

    def wrong(what):
        bad.append(what)
        print(f"{time.strftime('%H:%M:%S')} ERROR {what}", flush=True)

    with open(a.out, "w", buffering=1) as out:
        server = Program("server", args, out)
        time.sleep(1)
        clients = [Program(r, args, out) for r in ("steady", "second", "third")]
        steady = clients[0]

        def all_work(since, limit=15):
            """Each way of the client that is never killed has had answers in a report that began after `since`."""
            end = since + limit
            left = set(WAYS)
            while left and time.time() < end + 5:
                time.sleep(0.5)
                left = {w for w in WAYS if not any(l["t"] > since + 5 and l["ways"][w]["ok"] > 0 for l in steady.lines[-6:])}
            return left

        until, last_word = time.time() + a.hours * 3600, time.time()
        if left := all_work(time.time()):
            wrong(f"at the start no answers over {sorted(left)}")
        while time.time() < until and len(bad) < 20:
            pause = a.kill_every or 5
            time.sleep(max(0, min(pause, until - time.time())))
            if a.kill_every and time.time() < until:
                what = luck.choice(("kill client", "kill server", "stop server", "end server"))
                done[what] = done.get(what, 0) + 1
                if what == "kill client":
                    victim = luck.choice(clients[1:])
                    victim.end(signal.SIGKILL)
                    victim.start()
                elif what == "stop server":
                    server.process.send_signal(signal.SIGSTOP)
                    time.sleep(luck.choice((0.5, 3, 8)))
                    server.process.send_signal(signal.SIGCONT)
                else:
                    code = server.end(signal.SIGKILL if what == "kill server" else signal.SIGTERM)
                    if what == "end server" and code != 0:
                        wrong(f"the server was asked to end: {code}")
                    server.start()
                if left := all_work(time.time()):
                    wrong(f"after '{what}' no answers over {sorted(left)}")
            for q in (server, *clients):
                if q.process.poll() is not None:
                    wrong(f"{q.role} has ended by itself: {q.process.returncode}")
                    q.start()
            if time.time() - last_word > 600:
                last_word = time.time()
                l = steady.lines[-1]
                print(f"{time.strftime('%H:%M:%S')} {done} heap {l['heap'] // 1024} KiB, files {l['files']}, errors {len(bad)}", flush=True)
        for q in (*clients, server):
            if (code := q.end(signal.SIGTERM)) != 0:
                wrong(f"{q.role} at the end: {code}")
        if subprocess.run([exe, "remove", *args[1:]]).returncode != 0:
            wrong("the names of the shared memory cannot be removed")

    everything = [l for q in (server, *clients) for l in q.lines]
    if n := sum(1 for q in (server, *clients) for e in q.errors if e.startswith("WRONG")):
        wrong(f"{n} wrong answers")
    if (more := grows([l["heap"] for l in steady.lines])) > 256 * 1024:
        wrong(f"the heap of the steady client has grown by {more / 1024:.0f} KiB")
    # A pool of blobs keeps a file for each piece, and has as many as were ever needed at a time: some come late.
    if (more := grows([l["files"] for l in steady.lines])) > 8:
        wrong(f"the steady client has {more:.0f} more files")
    longest = max(({}, *[[l for l in server.lines if l["pid"] == pid] for pid in {l["pid"] for l in server.lines}]), key=len)
    if longest and (more := grows([l["heap"] for l in longest])) > 1024 * 1024:
        wrong(f"the heap of the server has grown by {more / 1024:.0f} KiB")
    if longest and (more := grows([l["files"] for l in longest])) > 8:
        wrong(f"the server has {more:.0f} more files")
    if longest:
        n = len(longest) // 8 or 1
        print("  server heap KiB", *(l["heap"] // 1024 for l in longest[::n]), "files", *(l["files"] for l in longest[::n]))
    print(f"{done}; {sum(w['ok'] for l in everything for w in l['ways'].values())} right answers")
    for w in WAYS:
        seen = [l["ways"][w] for l in steady.lines if l["ways"][w]["ok"]]
        errors = {}
        for l in steady.lines:
            for k, n in l["ways"][w]["errors"].items():
                errors[k] = errors.get(k, 0) + n
        n = len(seen) // 4
        if n:
            mid = lambda part, q: statistics.median(x[q] for x in part)
            print(f"  {w:5} p50 {mid(seen[n:2 * n], 'p50'):.0f} -> {mid(seen[-n:], 'p50'):.0f} us, p99 {mid(seen[n:2 * n], 'p99'):.0f} -> {mid(seen[-n:], 'p99'):.0f} us, errors {errors}")
    print("all well" if not bad else f"{len(bad)} errors")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
