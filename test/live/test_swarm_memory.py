"""A lamp gives the memory its swarm membership takes (~9 KB) back when it
leaves the swarm or is switched off in it, and is a full member again when it
comes back, also when that follows at once and with packets arriving meanwhile.

Needs two unpaired test lamps, LAMP_HOST and LAMP_HOST2 (skipped otherwise).
The swarms are throwaway ones; the fixtures are those of test_timed_swarm.py.
"""
import secrets
import threading
import time

import pytest

from test_timed_swarm import QUIET, _state, _until, lamp2, restore  # noqa: F401  (fixtures)

TAKEN = 6000     # membership takes more than this
BACK = 1500      # and afterwards no more than this is missing


def _free(lamp):
    """Free memory, the best of a few readings: a request takes some itself."""
    best = 0
    for _ in range(6):
        best = max(best, lamp.get("/api/health").json()["freeHeap"])
        time.sleep(0.25)
    return best


def _body():
    return {"id": secrets.token_hex(8), "key": secrets.token_hex(32), "channel": 0}


def _join(lamp, body):
    r = lamp.post("/api/swarm", json=body)
    assert r.status_code == 200, r.text


def _leave(lamp):
    r = lamp.delete("/api/swarm")
    assert r.status_code == 200, r.text


def _enable(lamp, on):
    r = lamp.post("/api/swarm/enable", json={"enabled": on})
    assert r.status_code == 200, r.text


def _worker(lamp):
    return lamp.get("/api/swarm/stats").json()["stackFree"] > 0


def _ended(lamp):
    end = time.time() + 3
    while _worker(lamp):
        assert time.time() < end, "the swarm task is still there 3 s after leaving"
        time.sleep(0.2)


def _mirrors(origin, member, brightness):
    """A change on one lamp reaches the other."""
    r = origin.post("/api/brightness", json={"brightness": brightness})
    assert r.status_code == 200, r.text
    time.sleep(QUIET)
    got = _until([member], lambda st: st[0]["brightness"] == brightness, 3)[0]["brightness"]
    assert got == brightness, f"{member.base} is at {got}, not {brightness}"


@pytest.fixture
def out(lamp, lamp2, restore):
    """Both lamps in no swarm, before and after."""
    for l in (lamp, lamp2):
        _leave(l)
        _ended(l)
    yield lamp, lamp2
    for l in (lamp, lamp2):
        _leave(l)


def test_leaving_gives_the_memory_back(out):
    lamp, _ = out
    before = _free(lamp)
    for _ in range(5):
        _join(lamp, _body())
        time.sleep(0.5)
        assert _worker(lamp)
        inside = _free(lamp)
        assert before - inside > TAKEN, (before, inside)
        _leave(lamp)
        _ended(lamp)
    after = _free(lamp)
    assert before - after < BACK, (before, after)


def test_switching_the_swarm_off_gives_the_memory_back(out):
    lamp, lamp2 = out
    before = _free(lamp)
    body = _body()
    for l in out:
        _join(l, body)
    time.sleep(1.5)
    _mirrors(lamp2, lamp, 61)
    _enable(lamp, False)
    _ended(lamp)
    assert before - _free(lamp) < BACK
    assert lamp.get("/api/swarm").json()["member"] is True
    lamp2.post("/api/brightness", json={"brightness": 72})
    time.sleep(QUIET)
    assert _state(lamp)["brightness"] == 61   # off: hears nothing
    _enable(lamp, True)
    time.sleep(1)
    _mirrors(lamp2, lamp, 63)
    _mirrors(lamp, lamp2, 64)


def test_a_change_made_just_before_leaving_stays_out_of_the_next_swarm(out):
    """The lamp sends a change 100 ms after it. Left in that time, it must not
    go to the swarm the lamp joins next."""
    lamp, lamp2 = out
    for i in range(8):
        next_swarm = _body()
        _leave(lamp2)
        _join(lamp2, next_swarm)
        _join(lamp, _body())
        time.sleep(0.8)
        lamp2.post("/api/brightness", json={"brightness": 90})
        time.sleep(1.5)   # with its late copies
        lamp.post("/api/brightness", json={"brightness": 20 + i})
        _leave(lamp)
        _ended(lamp)
        _join(lamp, next_swarm)
        time.sleep(QUIET)
        assert _state(lamp2)["brightness"] == 90, f"round {i}"
        _leave(lamp)


def test_leaving_and_joining_at_once_under_traffic(out):
    """The task is told to end and needed again at about the same moment, at
    many different moments, while the other lamp keeps sending."""
    lamp, lamp2 = out
    body = _body()
    up0 = lamp.get("/api/health").json()["uptime"]
    t0 = time.time()
    before = _free(lamp)
    for l in out:
        _join(l, body)
    done = threading.Event()

    def send():
        i = 0
        while not done.is_set():
            i += 1
            lamp2.post("/api/brightness", json={"brightness": 60 + i % 40})
            time.sleep(0.12)

    sender = threading.Thread(target=send)
    sender.start()
    try:
        for i in range(60):
            if i % 2:
                _leave(lamp)
                time.sleep(0.013 * (i % 11))
                _join(lamp, body)
            else:
                _enable(lamp, False)
                time.sleep(0.013 * (i % 11))
                _enable(lamp, True)
            time.sleep(0.05 * (i % 4))
    finally:
        done.set()
        sender.join()
    time.sleep(2)
    assert lamp.get("/api/health").json()["uptime"] >= up0 + int(time.time() - t0) - 2, "the lamp restarted"
    assert _worker(lamp)
    _mirrors(lamp2, lamp, 41)
    _mirrors(lamp, lamp2, 42)
    _leave(lamp)
    _ended(lamp)
    assert before - _free(lamp) < BACK
