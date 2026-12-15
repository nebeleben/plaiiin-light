"""A timed scene that moves a running effect's clock back leaves the lamp well.

A timed scene whose start look names the effect that is already running
re-bases that effect's clock, which can move it backwards. The fire effects
once took such a step as about 4.29e9 ms and spun for minutes; the stop then
gave up, the next start made a second player task, and after a few of those
the lamp ran out of memory and fell off the network.

Every test stores under a `tl-...` name and deletes it again, also when a
test fails. The module puts back the lamp's mode, colour, power and current
effect at the end.
"""
import time

import pytest

EFFECTS = ("dynfire", "fire")
SCENE = "tl-setback"


def _ok(r):
    assert r.status_code == 200, r.text
    return r


def _state(lamp):
    return _ok(lamp.get("/api/state")).json()


def _health(lamp):
    return _ok(lamp.get("/api/health")).json()


def _timed(lamp, method, path, json=None, limit=2.0):
    """The answer to one request, which must come within `limit` seconds."""
    t0 = time.monotonic()
    r = lamp.request(method, path, json=json)
    took = time.monotonic() - t0
    assert took < limit, f"{method} {path} took {took:.2f} s"
    return _ok(r)


@pytest.fixture(scope="module", autouse=True)
def lamp_ready(lamp):
    if not lamp.get("/api").json().get("timedScenes"):
        pytest.skip("the lamp plays no timed scenes")
    scripts = _ok(lamp.get("/api/js")).json()["scripts"]
    if any(e not in scripts for e in EFFECTS):
        pytest.skip("the lamp has no dynfire and fire")


@pytest.fixture(scope="module", autouse=True)
def restore(lamp, lamp_ready):
    s = _state(lamp)
    current = _ok(lamp.get("/api/play/current")).json()
    off_ms = _ok(lamp.get("/api/fade")).json()["offMs"]
    yield
    lamp.post("/api/stop")   # ends a run that is still going
    lamp.delete(f"/api/scenes/{SCENE}")
    _ok(lamp.post("/api/mode", json={"mode": "js"}))
    _ok(lamp.post("/api/color", json={"color": s["color"]}))
    _ok(lamp.post("/api/power", json={"on": s["on"]}))
    if not s["on"]:
        time.sleep(off_ms / 1000 + 1.5)
        lamp.post("/api/stop")
        if current["current"]:
            _ok(lamp.post("/api/play", json={"file": current["current"]}))   # while off this only selects it
    elif current["playing"]:
        _ok(lamp.post("/api/play", json={"file": current["playing"]}))
    else:
        lamp.post("/api/stop")
    if s["mode"] != "js":
        _ok(lamp.post("/api/mode", json={"mode": s["mode"]}))


@pytest.fixture
def scene(lamp):
    yield SCENE
    lamp.post("/api/stop")
    lamp.delete(f"/api/scenes/{SCENE}")


@pytest.fixture
def on(lamp):
    _ok(lamp.post("/api/mode", json={"mode": "js"}))
    _ok(lamp.post("/api/power", json={"on": True}))


@pytest.mark.parametrize("effect", EFFECTS)
def test_stop_after_a_clock_setback_is_quick_and_leaks_nothing(lamp, on, scene, effect):
    _ok(lamp.post("/api/stop"))
    time.sleep(1.5)
    baseline = _health(lamp)["freeHeap"]

    _ok(lamp.post("/api/play", json={"file": effect}))
    time.sleep(4)
    _ok(lamp.put(f"/api/scenes/{scene}", json={"script": effect, "cues": [{"at": 30, "script": effect}]}))
    _ok(lamp.post(f"/api/scenes/{scene}/activate"))   # the running effect's clock goes back about 4 s
    time.sleep(1.5)
    _timed(lamp, "POST", "/api/stop", limit=0.3)

    time.sleep(2)
    h = _health(lamp)
    assert h["freeHeap"] >= baseline - 2048, (baseline, h)
    assert h["fps"] == 0, h


def _at_loop_second(lamp, loop_ms, at_ms):
    """Waits until the lamp's clock is `at_ms` into a `loop_ms` loop, so the
    run starts on its start look, early in the loop. A lamp without the time
    starts a loop at 0 anyway."""
    t0 = time.time()
    ntp = lamp.get("/api/ntp").json()
    if not ntp.get("synced"):
        return
    now = ntp["now"] + (time.time() - t0) / 2 * 1000
    time.sleep(((at_ms - now) % loop_ms) / 1000)


def test_repeated_power_cycles_after_a_setback_keep_the_heap(lamp, on, scene):
    off_s = _ok(lamp.get("/api/fade")).json()["offMs"] / 1000
    _ok(lamp.post("/api/play", json={"file": "dynfire"}))
    time.sleep(2)
    _ok(lamp.put(f"/api/scenes/{scene}",
                 json={"script": "dynfire", "loop": 6, "cues": [{"at": 3, "script": "fire"}]}))
    # Started about 1 s into the loop, the run moves the running dynfire's
    # clock back by at least a second.
    _at_loop_second(lamp, 6000, 1000)
    _ok(lamp.post(f"/api/scenes/{scene}/activate"))
    first = _health(lamp)
    seen = []
    for i in range(8):
        _timed(lamp, "POST", "/api/power", json={"on": False})
        time.sleep(off_s + 0.7)   # the fade-out ends and stops the player
        _timed(lamp, "POST", "/api/mode", json={"mode": "js"})
        _timed(lamp, "POST", "/api/power", json={"on": True})
        time.sleep(1)
        h = _timed(lamp, "GET", "/api/health").json()
        seen.append((i + 1, h["freeHeap"], h["fps"]))
        # Checked every round, so a failing lamp is not pushed further.
        assert h["freeHeap"] >= first["freeHeap"] - 8192, (first, seen)
        assert h["fps"] <= 45, seen   # two players show about 66 or more
