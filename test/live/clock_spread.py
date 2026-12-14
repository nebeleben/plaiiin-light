#!/usr/bin/env python3
"""Measure how far apart several lamps' clocks are (GET /api/ntp, field "now").

Each round asks every lamp five times on one keep-alive connection and keeps
the answer with the shortest round trip; the lamp's clock is compared with
this computer's clock at the middle of that round trip. The computer's own
error cancels out of the spread (max offset minus min offset), so only the
lamps' disagreement and the network jitter remain. The summary also lists, per
lamp, its worst offset against this computer over the run.

Start the lamps at different times: lamps that sync in the same second share
their error and look closer together than they really are.

    python3 clock_spread.py [--minutes 60] [--every 30] [--token HOST=TOKEN ...] HOST HOST [HOST ...]

Exit code 0 = PASS (largest spread <= 50 ms and at most a quarter of the
rounds failed), 1 = FAIL, 2 = a lamp is not synced or the arguments are wrong.
"""
import argparse
import sys
import time

import requests

PROBES = 5            # GETs per lamp per round
TIMEOUT_S = 5
LIMIT_MS = 50.0       # largest allowed spread
COARSE_RTT_S = 0.040  # a kept round trip above this makes the result coarse


def offset_ms(t_send, t_recv, lamp_ms):
    """Lamp clock minus local clock (ms), local time taken mid round trip."""
    return lamp_ms - (t_send + t_recv) / 2 * 1000.0


def best(samples):
    """The (rtt_s, offset_ms) sample with the shortest round trip."""
    return min(samples, key=lambda s: s[0])


def spread(offsets):
    """Largest minus smallest offset of {lamp: offset_ms}."""
    values = list(offsets.values())
    return max(values) - min(values)


def worst_offset(offsets):
    """The signed offset with the largest magnitude, or None for no offsets."""
    values = list(offsets)
    if not values:
        return None
    return max(values, key=abs)


class NotSynced(Exception):
    pass


def out(text=""):
    print(text, flush=True)


def probe(session, host, token):
    """One lamp, one round: best (rtt_s, offset_ms) of PROBES requests."""
    headers = {"Authorization": "Bearer " + token} if token else {}
    samples = []
    for _ in range(PROBES):
        t0 = time.time()
        r = session.get("http://%s/api/ntp" % host, headers=headers, timeout=TIMEOUT_S)
        t1 = time.time()
        r.raise_for_status()
        j = r.json()
        if not j.get("synced") or j.get("now") is None:
            raise NotSynced("%s is not synced to a time server (/api/ntp: %s)" % (host, j))
        samples.append((t1 - t0, offset_ms(t0, t1, j["now"])))
    return best(samples)


def main(argv=None):
    ap = argparse.ArgumentParser(
        description="Measure the clock spread between lamps. Start the lamps at "
                    "different times: lamps that sync in the same second share "
                    "their error and look closer together than they are.")
    ap.add_argument("hosts", nargs="+", metavar="HOST")
    ap.add_argument("--minutes", type=float, default=60)
    ap.add_argument("--every", type=float, default=30, help="seconds between rounds")
    ap.add_argument("--token", action="append", default=[], metavar="HOST=TOKEN",
                    help="bearer token for a paired lamp (repeatable)")
    args = ap.parse_args(argv)
    if len(args.hosts) < 2:
        ap.error("give at least two lamps")
    tokens = {}
    for t in args.token:
        host, sep, tok = t.partition("=")
        if not sep or not host or not tok:
            ap.error("--token expects HOST=TOKEN, got %r" % t)
        tokens[host] = tok

    sessions = {h: requests.Session() for h in args.hosts}
    rounds = max(1, int(args.minutes * 60 / args.every) + 1)
    worst = None
    history = {h: [] for h in args.hosts}
    failed = 0
    coarse = False

    for n in range(rounds):
        started = time.time()
        stamp = time.strftime("%H:%M:%S")
        offsets, parts, errors = {}, [], []
        for h in args.hosts:
            try:
                rtt, off = probe(sessions[h], h, tokens.get(h))
            except NotSynced as e:
                out("ABORT: %s" % e)
                return 2
            except (requests.RequestException, ValueError) as e:
                errors.append("%s: %s" % (h, e))
                continue
            offsets[h] = off
            history[h].append(off)
            parts.append("%s %+.1f ms (rtt %.1f ms)" % (h, off, rtt * 1000))
            if rtt > COARSE_RTT_S:
                coarse = True
        if errors:
            failed += 1
            out("%s  round %d/%d FAILED  %s" % (stamp, n + 1, rounds, "; ".join(errors + parts)))
        else:
            s = spread(offsets)
            worst = s if worst is None else max(worst, s)
            out("%s  round %d/%d  %s  spread %.1f ms" % (stamp, n + 1, rounds, "  ".join(parts), s))
        if n < rounds - 1:
            time.sleep(max(0.0, args.every - (time.time() - started)))

    out()
    out("rounds: %d, failed: %d" % (rounds, failed))
    if worst is None:
        out("largest spread: n/a (no complete round)")
    else:
        out("largest spread: %.1f ms (limit %.0f ms)" % (worst, LIMIT_MS))
    for h in args.hosts:
        w = worst_offset(history[h])
        out("%s: worst offset %s" % (h, "n/a" if w is None else "%+.1f ms" % w))
    if coarse:
        out("WARNING: a kept round trip exceeded %.0f ms - measurement too coarse" % (COARSE_RTT_S * 1000))
    ok = worst is not None and worst <= LIMIT_MS and failed * 4 <= rounds
    out("PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
