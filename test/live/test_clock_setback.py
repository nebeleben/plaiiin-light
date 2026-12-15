"""A timed scene that moves a running effect's clock back leaves the lamp well.

A timed scene whose start look names the effect that is already running
re-bases that effect's clock, which can move it backwards. The fire effects
once took such a step as about 4.29e9 ms and spun for minutes; the stop then
gave up, the next start made a second player task, and after a few of those
the lamp ran out of memory and fell off the network.

A script effect may keep time stamps in its state. When a timed scene would
move its clock back by more than a second it begins again instead (fresh
state); a smaller step, a clock correction, re-bases it. Hardcoded effects
are always re-based. The probe script below shows which happened: it renders
slowly (about 10 fps instead of 33) once it has seen its clock go back with
its state kept.

Every test stores under a `tl-...` name and deletes it again, also when a
test fails; the probe script is uploaded for the module and deleted at its
end. The module puts back the lamp's mode, colour, power and current effect.
"""
import time

import pytest
import requests

EFFECTS = ("dynfire", "fire")
SCENE = "tl-setback"
PROBE = "tlstamp"
# Keeps the time of its last frame; a clock that went back with that state
# kept makes it slow (200 extra loop turns per pixel), for good.
PROBE_SOURCE = """// @description Test probe: slow once its clock went back with its state kept
// @state stamp : 0
// @state slow : 0
function shade(x, y, idx, frame, base, params) {
  if (idx == 0) {
    if (time < stamp) { slow = 1; }
    stamp = time;
  }
  let acc = 0;
  if (slow > 0) {
    for (let i = 0; i < 200; i++) { acc = acc + 1; }
  }
  emit(acc % 256, 0, 0);
}
"""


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


@pytest.fixture(scope="module")
def probe(lamp, restore):
    r = requests.put(f"{lamp.base}/api/js/{PROBE}", data=PROBE_SOURCE.encode(),
                     headers={"Authorization": f"Bearer {lamp.admin_token}",
                              "Content-Type": "text/plain"}, timeout=10)
    assert r.status_code == 200, r.text
    yield PROBE
    lamp.post("/api/stop")
    lamp.delete(f"/api/js/{PROBE}")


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

    _ok(lamp.put(f"/api/scenes/{scene}", json={"script": effect, "cues": [{"at": 30, "script": effect}]}))
    # The stop once waited its full 500 ms for an effect that was spinning and
    # then gave up, every time. A stop that works answers in about 50 ms, but
    # one answer in a hundred from a lamp takes over 250 ms whatever was asked
    # (a ping does too: the network). So a slow answer is tried again, twice:
    # the fastest of them must be quick.
    took = []
    for _ in range(3):
        _ok(lamp.post("/api/play", json={"file": effect}))
        time.sleep(4)
        _ok(lamp.post(f"/api/scenes/{scene}/activate"))   # the running effect's clock goes back about 4 s
        time.sleep(1.5)
        t0 = time.monotonic()
        _ok(lamp.post("/api/stop"))
        took.append(time.monotonic() - t0)
        if took[-1] < 0.3:
            break
        time.sleep(1.5)
    assert min(took) < 0.3, f"POST /api/stop took {[round(t, 2) for t in took]} s"

    time.sleep(2)
    h = _health(lamp)
    assert h["freeHeap"] >= baseline - 2048, (baseline, h)
    assert h["fps"] == 0, h


def _at_loop_second(lamp, loop_ms, at_ms):
    """Waits until the lamp's clock is `at_ms` into a `loop_ms` loop, so the
    run starts on its start look, early in the loop. A lamp without the time
    starts a loop at 0 anyway. True when the lamp has the time."""
    t0 = time.time()
    ntp = lamp.get("/api/ntp").json()
    if not ntp.get("synced"):
        return False
    now = ntp["now"] + (time.time() - t0) / 2 * 1000
    time.sleep(((at_ms - now) % loop_ms) / 1000)
    return True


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


def _fps(lamp, name):
    s = _state(lamp)
    assert s["current"] == name, s
    return s["fps"]


def test_a_script_is_re_based_by_a_small_step_back_and_begins_again_at_a_wrap(lamp, on, scene, probe):
    colour = _state(lamp)["color"]
    doc = {"script": probe, "loop": 10, "cues": [{"at": 9, "color": colour}]}
    _ok(lamp.put(f"/api/scenes/{scene}", json=doc))
    if not _at_loop_second(lamp, 10000, 9500):
        pytest.skip("the lamp has no time (set NTP_SERVER)")
    _ok(lamp.post("/api/play", json={"file": probe}))
    # Activated 2 s into the loop with the probe's clock at about 2.5 s: a
    # correction of about half a second back, which re-bases (state kept).
    _at_loop_second(lamp, 10000, 2000)
    _ok(lamp.post(f"/api/scenes/{scene}/activate"))
    time.sleep(5.5)                                   # loop at 7.5 s
    assert _fps(lamp, probe) < 20, "a small step back restarted the script"
    time.sleep(6.5)                                   # wrapped at 10 s; loop at 4 s
    fps = _fps(lamp, probe)
    assert 25 <= fps <= 45, f"the script did not begin again at the wrap: {fps} fps"
    assert _state(lamp)["timeline"] is not None


def test_a_scene_begins_again_a_script_that_played_for_5_s(lamp, on, scene, probe):
    _ok(lamp.post("/api/play", json={"file": probe}))
    time.sleep(5)
    _ok(lamp.put(f"/api/scenes/{scene}", json={"script": probe, "cues": [{"at": 30, "script": probe}]}))
    _ok(lamp.post(f"/api/scenes/{scene}/activate"))   # its clock would go back 5 s
    time.sleep(6)
    fps = _fps(lamp, probe)
    assert 25 <= fps <= 45, f"the script was re-based instead of begun again: {fps} fps"


def test_a_hardcoded_effect_carries_on_after_a_scene_start_and_a_wrap(lamp, on, scene):
    """Not restarted: the API shows no difference between a re-based and a
    restarted hardcoded effect; this pins that it plays on, alone, at full
    speed and without a leak (the restart is excluded by reading the code)."""
    colour = _state(lamp)["color"]
    _ok(lamp.post("/api/stop"))
    time.sleep(1.5)
    baseline = _health(lamp)["freeHeap"]
    _ok(lamp.post("/api/play", json={"file": "dynfire"}))
    time.sleep(5)
    _ok(lamp.put(f"/api/scenes/{scene}",
                 json={"script": "dynfire", "loop": 4, "cues": [{"at": 3, "color": colour}]}))
    _at_loop_second(lamp, 4000, 500)
    _ok(lamp.post(f"/api/scenes/{scene}/activate"))   # back about 4.5 s, then a wrap every 4 s
    time.sleep(9)
    fps = _fps(lamp, "dynfire")
    assert 25 <= fps <= 45, fps
    _timed(lamp, "POST", "/api/stop", limit=0.3)
    time.sleep(2)
    assert _health(lamp)["freeHeap"] >= baseline - 2048
