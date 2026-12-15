#!/usr/bin/env python3
"""Measure how far apart two lamps play the same timed scene.

Stores a 30 s run-once scene on both lamps (one cue at its end that sets the
brightness each lamp already has, so nothing visible changes), reads `now`
from the first lamp's GET /api/ntp, activates both with startAt = now + 1500,
then every second for 20 s reads state.timeline.pos from both, with the send
and receive time of each request. The scene is removed again at the end.

Each reading places the lamp's start on this computer's clock: with the
midpoint math of clock_spread.py, start = (middle of the round trip) - pos.
Compared at a common instant, two lamps are as far apart as their starts.

`pos` comes rounded to 0.1 s, so one reading only says the start lies between
t_send - pos - 0.05 and t_recv - pos + 0.05. The readings are taken at offsets
that shift by 37 ms a round, so together they narrow each lamp's start down;
the middle of what is left is the estimate, and the difference between the
two lamps' estimates is the result. The per-round midpoint differences are
printed too; they carry up to 0.1 s of rounding.

    python3 timeline_spread.py [--token HOST=TOKEN ...] HOST HOST

Exit code 0 = PASS (difference <= 50 ms plus the larger half round trip),
1 = FAIL, 2 = a lamp has no time, refused the scene, or the arguments are wrong.
"""
import argparse
import statistics
import sys
import time

import requests

from clock_spread import offset_ms

NAME = "tl-spread"
LEN_S = 30
ROUNDS = 20
LEAD_MS = 1500
LIMIT_MS = 50.0
ROUNDING_S = 0.05     # pos is rounded to 0.1 s
TIMEOUT_S = 5


def out(text=""):
    print(text, flush=True)


class Lamp:
    def __init__(self, host, token):
        self.host = host
        self.s = requests.Session()
        if token:
            self.s.headers["Authorization"] = "Bearer " + token

    def url(self, path):
        return "http://%s%s" % (self.host, path)

    def get(self, path):
        r = self.s.get(self.url(path), timeout=TIMEOUT_S)
        r.raise_for_status()
        return r.json()

    def request(self, method, path, body=None):
        return self.s.request(method, self.url(path), json=body, timeout=TIMEOUT_S)


def start_of(t_send, t_recv, pos_s):
    """The lamp's start on this computer's clock (s), clock_spread's midpoint math."""
    return -offset_ms(t_send, t_recv, pos_s * 1000.0) / 1000.0


def bounds(samples):
    """The interval of starts every reading allows, or None when they disagree."""
    lo = max(ts - pos - ROUNDING_S for ts, tr, pos in samples)
    hi = min(tr - pos + ROUNDING_S for ts, tr, pos in samples)
    return (lo, hi) if lo <= hi else None


def main(argv=None):
    ap = argparse.ArgumentParser(description="Measure how far apart two lamps play one timed scene.")
    ap.add_argument("hosts", nargs=2, metavar="HOST")
    ap.add_argument("--token", action="append", default=[], metavar="HOST=TOKEN",
                    help="bearer token for a paired lamp (repeatable)")
    args = ap.parse_args(argv)
    tokens = {}
    for t in args.token:
        host, sep, tok = t.partition("=")
        if not sep or not host or not tok:
            ap.error("--token expects HOST=TOKEN, got %r" % t)
        tokens[host] = tok
    lamps = [Lamp(h, tokens.get(h)) for h in args.hosts]

    for lamp in lamps:
        if not lamp.get("/api/ntp").get("synced"):
            out("ABORT: %s has no time (GET /api/ntp not synced)" % lamp.host)
            return 2
    try:
        for lamp in lamps:
            doc = {"cues": [{"at": LEN_S, "brightness": lamp.get("/api/state")["brightness"]}]}
            r = lamp.request("PUT", "/api/scenes/" + NAME, doc)
            if r.status_code != 200:
                out("ABORT: %s refused the scene: %s %s" % (lamp.host, r.status_code, r.text))
                return 2
        start_at = int(lamps[0].get("/api/ntp")["now"]) + LEAD_MS
        for lamp in lamps:
            r = lamp.request("POST", "/api/scenes/%s/activate" % NAME, {"startAt": start_at})
            got = r.json() if r.status_code == 200 else {}
            if not (got.get("timed") and got.get("clock")):
                out("ABORT: %s did not start a timed run on the clock: %s %s" % (lamp.host, r.status_code, r.text))
                return 2
        out("startAt %d, %d rounds" % (start_at, ROUNDS))

        samples = {l.host: [] for l in lamps}   # (t_send, t_recv, pos_s)
        rtts = {l.host: [] for l in lamps}
        per_round = []
        first = time.time() + LEAD_MS / 1000.0 + 0.5
        for k in range(ROUNDS):
            time.sleep(max(0.0, first + k + (k * 0.037) % 0.1 - time.time()))
            starts, parts = {}, []
            for lamp in lamps:
                t0 = time.time()
                tl = lamp.get("/api/state")["timeline"]
                t1 = time.time()
                if not tl or tl["waiting"]:
                    parts.append("%s not playing (%s)" % (lamp.host, tl))
                    continue
                samples[lamp.host].append((t0, t1, tl["pos"]))
                rtts[lamp.host].append(t1 - t0)
                starts[lamp.host] = start_of(t0, t1, tl["pos"])
                parts.append("%s pos %.1f (rtt %.0f ms)" % (lamp.host, tl["pos"], (t1 - t0) * 1000))
            if len(starts) == 2:
                d = (starts[lamps[1].host] - starts[lamps[0].host]) * 1000
                per_round.append(d)
                parts.append("midpoint difference %+.0f ms" % d)
            out("round %2d  %s" % (k + 1, "  ".join(parts)))
    finally:
        for lamp in lamps:
            try:
                lamp.request("DELETE", "/api/scenes/" + NAME)
            except requests.RequestException:
                out("WARNING: could not remove %s from %s" % (NAME, lamp.host))

    if any(len(v) < ROUNDS // 2 for v in samples.values()):
        out("FAIL: too few readings while playing: %s" % {h: len(v) for h, v in samples.items()})
        return 1
    est, width = {}, {}
    for h, v in samples.items():
        b = bounds(v)
        if b is None:   # the readings disagree (a clock moved): fall back to the mean
            est[h] = statistics.mean(start_of(*s) for s in v)
            width[h] = None
            out("%s: readings disagree, using the mean of the midpoints" % h)
        else:
            est[h] = (b[0] + b[1]) / 2
            width[h] = (b[1] - b[0]) * 1000
    diff = abs(est[lamps[1].host] - est[lamps[0].host]) * 1000
    half_rtt = max(statistics.median(v) for v in rtts.values()) / 2 * 1000
    limit = LIMIT_MS + half_rtt
    out()
    for h in samples:
        out("%s: start known to %s, median rtt %.0f ms" % (
            h, "n/a" if width[h] is None else "%.0f ms" % width[h], statistics.median(rtts[h]) * 1000))
    if per_round:
        out("per-round midpoint differences: %+.0f .. %+.0f ms (each with up to 100 ms of rounding)"
            % (min(per_round), max(per_round)))
    if None not in width.values():
        out("largest difference the readings allow: %.1f ms" % (diff + (width[lamps[0].host] + width[lamps[1].host]) / 2))
    out("difference: %.1f ms (limit %.1f ms = %.0f + half round trip %.1f)"
        % (diff, limit, LIMIT_MS, half_rtt))
    ok = diff <= limit
    out("PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
