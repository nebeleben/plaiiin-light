"""Timed scenes in a swarm: starting one on a member starts every member's own
scene of that name at the same moment.

Needs two unpaired test lamps, LAMP_HOST and LAMP_HOST2 (skipped otherwise),
and is meant to run with NTP_SERVER set (both lamps have the time). The module
pairs the second lamp, joins both to a throwaway swarm (random id and key, so
no other lamp can hear it) and leaves it again at the end, also when a test
fails; after that it puts back each lamp's power, colour, brightness and
effect. Every test stores under a `sw-...` name, deleted on both lamps after
the test (deleting the running scene ends its run).
"""
import os
import secrets
import statistics
import time

import pytest
import requests

from conftest import LampClient

TIMEOUT = 10
NAME = "sw-timed"
# After a change on one lamp the test asks neither lamp anything for this
# long: the packets it causes go out within ~150 ms.
QUIET = 0.8


@pytest.fixture(scope="module")
def lamp2():
    host = os.environ.get("LAMP_HOST2")
    if not host or not os.environ.get("LAMP_HOST"):
        pytest.skip("LAMP_HOST and LAMP_HOST2 not set")
    base = f"http://{host}"
    state = requests.get(base + "/api/pair", timeout=TIMEOUT).json()
    assert state.get("mode") == "unpaired", f"second test lamp must be unpaired, got {state}"
    r = requests.post(base + "/api/pair", timeout=TIMEOUT)
    r.raise_for_status()
    token = r.json()["token"]
    try:
        yield LampClient(host, token)
    finally:
        r = requests.delete(base + "/api/pair", headers={"Authorization": f"Bearer {token}"},
                            timeout=TIMEOUT)
        assert r.ok, f"unpair failed: {r.status_code} {r.text}"


def _state(lamp):
    r = lamp.get("/api/state")
    assert r.status_code == 200, r.text
    return r.json()


def _put_back(lamp, s, current):
    lamp.post("/api/color", json={"color": s["color"]})
    lamp.post("/api/brightness", json={"brightness": s["brightness"]})
    # The effect first, then the mode: selecting an effect does not change the
    # mode, and a member in another mode may have changed this lamp's.
    if s["mode"] == "js" and current:
        lamp.post("/api/play", json={"file": current})
    if s["mode"] in ("api", "js", "frame"):
        lamp.post("/api/mode", json={"mode": s["mode"]})
    lamp.post("/api/power", json={"on": s["on"]})
    if not s["on"]:
        # An effect can keep running on the dark lamp after a power-off (the
        # fade-out's end is sometimes seen by a render frame first and the
        # fade task never calls back; older than timed scenes): stop it.
        time.sleep(1.5)
        lamp.post("/api/stop")


@pytest.fixture(scope="module")
def restore(lamp, lamp2):
    """Puts back both lamps' look once they have left the swarm."""
    saved = [(l, _state(l), l.get("/api/play/current").json().get("current")) for l in (lamp, lamp2)]
    yield
    for l, s, current in saved:
        _put_back(l, s, current)


@pytest.fixture(scope="module")
def swarm(lamp, lamp2, restore):
    """Both lamps in a throwaway swarm, switched on; left again at the end."""
    body = {"id": secrets.token_hex(8), "key": secrets.token_hex(32), "channel": 0}
    try:
        for l in (lamp, lamp2):
            r = l.post("/api/swarm", json=body)
            assert r.status_code == 200, r.text
        for l in (lamp, lamp2):
            assert l.post("/api/power", json={"on": True}).status_code == 200
        time.sleep(1.5)   # the two power-on snapshots cross and are applied
        yield lamp, lamp2
    finally:
        stack = lamp2.get("/api/swarm/stats").json().get("stackFree")   # 0 once it has left
        for l in (lamp, lamp2):
            try:
                l.delete("/api/swarm")
            except requests.RequestException:
                pass
        print(f"\nswarm worker stack free (high-water mark) on {lamp2.base}: {stack} bytes")
        for l in (lamp, lamp2):
            got = l.get("/api/swarm").json()
            assert got["member"] is False, f"{l.base} is still in the swarm: {got}"


@pytest.fixture(scope="module")
def effects(lamp, lamp2):
    names = lamp.get("/api/js").json()["scripts"]
    other = set(lamp2.get("/api/js").json()["scripts"])
    both = [n for n in names if n in other]
    assert len(both) >= 2, "both lamps need two effects in common"
    return both[0], both[1]


@pytest.fixture
def scenes(swarm):
    """Both lamps on (so a test never depends on the one before); remembers
    every (lamp, name) a test stores and deletes them at the end."""
    off = [l for l in swarm if not _state(l)["on"]]
    for l in off:
        assert l.post("/api/power", json={"on": True}).status_code == 200
    if off:
        time.sleep(1.5)   # their snapshots reach the other lamp and are applied
    stored = []

    class Scenes:
        def put(self, lamp, name, doc):
            stored.append((lamp, name))
            r = lamp.put(f"/api/scenes/{name}", json=doc)
            assert r.status_code == 200, r.text

    try:
        yield Scenes()
    finally:
        for lamp, name in stored:
            lamp.delete(f"/api/scenes/{name}")
        # Deleting a running scene ends the run, and the lamp sends its state
        # three times over ~0.5 s so every member ends its run too; the next
        # test starts after that, not into it.
        time.sleep(QUIET)


def _until(lamps, ok, seconds, every=0.3):
    """[state of each lamp] once ok(states) holds, or the last ones after `seconds`."""
    end = time.time() + seconds
    while True:
        states = [_state(l) for l in lamps]
        if ok(states) or time.time() >= end:
            return states
        time.sleep(every)


def _rx(lamp):
    """ESP-NOW frames the lamp's radio has received since boot."""
    return lamp.get("/api/swarm/stats").json()["rx"]


def _heard(lamp, rx0, sent):
    """For a failure message: how many frames the radio got."""
    return (f"{lamp.base} received {_rx(lamp) - rx0} frame(s); {sent} packet(s) were sent, "
            "each two to five times (ESP-NOW has no retry)")


def _brief(states):
    keys = ("on", "scene", "current", "color", "brightness", "timeline")
    return [{k: s.get(k) for k in keys} for s in states]


def _playing(states):
    return all(s["timeline"] and not s["timeline"]["waiting"] for s in states)


def _start(lamp):
    """Where the run started on this computer's clock: the middle of the
    request minus the position (as in timeline_spread.py)."""
    t0 = time.time()
    tl = _state(lamp)["timeline"]
    t1 = time.time()
    assert tl and not tl["waiting"], tl
    return (t0 + t1) / 2 - tl["pos"]


def _timed_doc(effect, brightness):
    """20 s, run once; the cue at its end keeps the brightness the start sets."""
    return {"script": effect, "brightness": brightness, "cues": [{"at": 20, "brightness": brightness}]}


def _start_both(lamp, lamp2, scenes, effects):
    a, _ = effects
    scenes.put(lamp, NAME, _timed_doc(a, 90))
    scenes.put(lamp2, NAME, _timed_doc(a, 160))

    rx0 = _rx(lamp2)
    r = lamp.post(f"/api/scenes/{NAME}/activate")
    assert r.status_code == 200 and r.json()["timed"] is True, r.text
    time.sleep(QUIET)   # within 2 s of the activation:
    states = _until((lamp, lamp2), lambda st: all(s["timeline"] for s in st), 2 - QUIET)
    # kind 1, then kind 3 three times
    assert all(s["timeline"] for s in states), (_brief(states), _heard(lamp2, rx0, 4))
    states = _until((lamp, lamp2), _playing, 2)
    assert _playing(states), states
    return states


def test_start_on_one_member_starts_both(swarm, scenes, effects):
    lamp, lamp2 = swarm
    _start_both(lamp, lamp2, scenes, effects)
    starts = {l.base: [] for l in swarm}
    for _ in range(5):
        for l in swarm:
            starts[l.base].append(_start(l))
        time.sleep(0.2)
    diff = abs(statistics.median(starts[lamp.base]) - statistics.median(starts[lamp2.base]))
    assert diff <= 0.15, f"the two runs started {diff:.3f} s apart"
    s1, s2 = _state(lamp), _state(lamp2)
    assert s1["scene"] == NAME and s2["scene"] == NAME, (s1, s2)
    # Each plays its own document; a state snapshot from the origin would have
    # ended the peer's run and given it the origin's brightness.
    assert s1["brightness"] == 90 and s2["brightness"] == 160, (s1, s2)
    assert s1["timeline"] and s2["timeline"], (s1, s2)


def test_change_just_before_a_start_does_not_end_the_member_runs(swarm, scenes, effects):
    """A change still waiting to be sent when a timed start is made (here a
    brightness, then the activation with no pause, as Home Assistant does)
    goes out before the start: after it, its snapshot would end the member's
    new run and cancel the copies of the start packet."""
    lamp, lamp2 = swarm
    a, _ = effects
    scenes.put(lamp, NAME, _timed_doc(a, 90))
    scenes.put(lamp2, NAME, _timed_doc(a, 160))
    time.sleep(QUIET)
    rx0 = _rx(lamp2)
    assert lamp.post("/api/brightness", json={"brightness": 33}).status_code == 200
    r = lamp.post(f"/api/scenes/{NAME}/activate")
    assert r.status_code == 200 and r.json()["timed"] is True, r.text
    time.sleep(3)
    states = [_state(l) for l in swarm]
    # the snapshot, kind 1, then kind 3 three times
    assert _playing(states) and all(s["scene"] == NAME for s in states), (_brief(states), _heard(lamp2, rx0, 5))
    assert states[0]["brightness"] == 90 and states[1]["brightness"] == 160, _brief(states)


def _power(lamp, on):
    assert lamp.post("/api/power", json={"on": on}).status_code == 200


def _all_on(lamps, on):
    time.sleep(QUIET)
    return _until(lamps, lambda st: all(s["on"] is on for s in st), 3)


def test_power_from_one_member_keeps_both_running(swarm, scenes, effects):
    lamp, lamp2 = swarm
    _start_both(lamp, lamp2, scenes, effects)
    rx0 = _rx(lamp2)
    _power(lamp, False)
    off = _all_on(swarm, False)
    assert all(s["on"] is False and s["timeline"] for s in off), (_brief(off), _heard(lamp2, rx0, 1))
    time.sleep(1)
    later = [_state(l) for l in swarm]
    for before, after in zip(off, later):
        assert after["on"] is False and after["timeline"], after
        assert after["timeline"]["pos"] > before["timeline"]["pos"], (before, after)
    rx0 = _rx(lamp2)
    _power(lamp, True)
    on = _all_on(swarm, True)
    assert all(s["on"] is True and s["timeline"] and s["scene"] == NAME for s in on), (_brief(on), _heard(lamp2, rx0, 1))


def test_colour_change_on_one_member_ends_both(swarm, scenes, effects):
    lamp, lamp2 = swarm
    _start_both(lamp, lamp2, scenes, effects)
    rx0 = _rx(lamp2)
    assert lamp.post("/api/color", json={"color": [12, 34, 56]}).status_code == 200
    time.sleep(QUIET)
    assert _state(lamp)["timeline"] is None
    s2 = _until([lamp2], lambda st: st[0]["timeline"] is None, 3)[0]
    # a run ended by hand: the snapshot is sent three times
    assert s2["timeline"] is None, (_brief([s2]), _heard(lamp2, rx0, 3))
    assert s2["color"] == [12, 34, 56], "the change itself is mirrored as always"


def test_member_without_the_scene_is_left_alone(swarm, scenes, effects):
    lamp, lamp2 = swarm
    a, b = effects
    # A look on the second lamp that the first lamp's scene does not have
    # (set on both lamps: the swarm mirrors it).
    assert lamp2.post("/api/play", json={"file": b}).status_code == 200
    assert lamp2.post("/api/color", json={"color": [10, 20, 30]}).status_code == 200
    assert lamp2.post("/api/brightness", json={"brightness": 140}).status_code == 200
    time.sleep(1)
    before = _state(lamp2)
    assert before["current"] == b and before["brightness"] == 140, before
    scenes.put(lamp, NAME, {"script": a, "color": [200, 0, 0], "brightness": 90,
                            "cues": [{"at": 20, "brightness": 90}]})
    rx0 = _rx(lamp2)
    r = lamp.post(f"/api/scenes/{NAME}/activate")
    assert r.status_code == 200 and r.json()["timed"] is True, r.text
    time.sleep(QUIET)
    s1 = _until([lamp], lambda st: _playing(st) and st[0]["brightness"] == 90, 3)[0]
    assert s1["timeline"] and s1["brightness"] == 90, s1
    time.sleep(1.5)
    # kind 1 and at least one copy of kind 3 reached it (not a vacuous pass)
    assert _rx(lamp2) - rx0 >= 2, "the second lamp never heard the start"
    after = _state(lamp2)
    for key in ("color", "brightness", "current", "mode", "on", "scene"):
        assert after[key] == before[key], (key, before, after)
    assert after["timeline"] is None, after


def test_plain_scene_still_mirrors(swarm, scenes, effects):
    lamp, lamp2 = swarm
    _, b = effects
    doc = {"script": b, "color": [0, 200, 0], "brightness": 70}
    scenes.put(lamp, "sw-plain", doc)
    scenes.put(lamp2, "sw-plain", doc)
    rx0 = _rx(lamp2)
    r = lamp.post("/api/scenes/sw-plain/activate")
    assert r.status_code == 200 and r.json()["timed"] is False, r.text
    time.sleep(QUIET)
    # kind 1 (the name), then the state snapshot
    s2 = _until([lamp2], lambda st: st[0]["scene"] == "sw-plain" and st[0]["brightness"] == 70, 3)[0]
    assert s2["scene"] == "sw-plain" and s2["current"] == b, (_brief([s2]), _heard(lamp2, rx0, 2))
    assert s2["color"] == [0, 200, 0] and s2["brightness"] == 70, s2
    assert s2["timeline"] is None, s2


def test_a_change_goes_out_more_than_once(swarm, scenes):
    """ESP-NOW broadcasts are not acknowledged and a lamp misses some (3 to
    9 % between the two test lamps; when each change went out once, about one
    change in fifteen was not followed). Every packet a lamp originates goes
    out twice at once and, as long as nothing newer has happened, three more
    times within about 1.1 s, all with the same seq: the member applies the
    first it gets and drops the rest as copies."""
    lamp, lamp2 = swarm
    n = 20
    time.sleep(QUIET)
    before = lamp2.get("/api/swarm/stats").json()
    missed = []
    for i in range(n):
        v = 40 + i
        assert lamp.post("/api/brightness", json={"brightness": v}).status_code == 200
        time.sleep(1.4)   # the snapshot after ~0.1 s, its last copy ~1.1 s later
        if _state(lamp2)["brightness"] != v:
            missed.append(v)
    after = lamp2.get("/api/swarm/stats").json()
    copies = after["dropReplay"] - before["dropReplay"]
    applied = after["applied"] - before["applied"]
    heard = f"{lamp2.base}: {applied} of {n} changes applied, {copies} of {4 * n} copies dropped"
    assert copies >= 2 * n, heard
    assert not missed, (missed, heard)


def test_power_and_look_together_end_the_member_run(swarm, scenes, effects):
    """A snapshot that changes power and look at once (here: a plain scene the
    member lacks, activated with "on": true on a switched-off origin) ends the
    member's run too: after a run ends on the origin, the origin sends its
    snapshot three times; the member takes the first it gets as a power
    change and a later one, with its power now the same, as the look."""
    lamp, lamp2 = swarm
    _, b = effects
    _start_both(lamp, lamp2, scenes, effects)
    rx0 = _rx(lamp2)
    _power(lamp, False)
    off = _all_on(swarm, False)
    assert all(s["on"] is False and s["timeline"] for s in off), (_brief(off), _heard(lamp2, rx0, 1))
    scenes.put(lamp, "sw-on", {"script": b, "color": [0, 90, 200], "brightness": 60})
    rx0 = _rx(lamp2)
    r = lamp.post("/api/scenes/sw-on/activate", json={"on": True})
    assert r.status_code == 200 and r.json()["power"] == "on", r.text
    t0 = time.time()
    time.sleep(0.5)

    def done(st):
        return (all(s["on"] is True and s["timeline"] is None for s in st)
                and st[1]["color"] == [0, 90, 200] and st[1]["brightness"] == 60)

    states = _until(swarm, done, 1.0, every=0.2)
    took = time.time() - t0
    # kind 1 (a scene it lacks) and the snapshot three times
    assert done(states), (_brief(states), _heard(lamp2, rx0, 4))
    assert took <= 1.6, f"took {took:.2f} s"
