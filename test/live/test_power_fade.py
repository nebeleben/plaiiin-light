"""Switching the lamp off stops what it plays, once the fade-out has ended.

Power-off fades the live effect out; at the end of the fade the strip is
cleared and the effect is stopped. Power-on during the fade-out reverses it
and keeps the effect. With a fade-off time of 0 the effect stops at once.
The module puts back the lamp's mode, colour, power and current
effect at the end, also when a test fails.
"""
import time

import pytest

ROUNDS = 12


def _state(lamp):
    r = lamp.get("/api/state")
    assert r.status_code == 200, r.text
    return r.json()


def _current(lamp):
    r = lamp.get("/api/play/current")
    assert r.status_code == 200, r.text
    return r.json()


def _ok(r):
    assert r.status_code == 200, r.text
    return r


def _power(lamp, on):
    _ok(lamp.post("/api/power", json={"on": on}))


def _play(lamp, name):
    _ok(lamp.post("/api/play", json={"file": name}))


@pytest.fixture(scope="module")
def fade(lamp):
    r = lamp.get("/api/fade")
    assert r.status_code == 200, r.text
    f = r.json()
    return f["onMs"] / 1000, f["offMs"] / 1000


@pytest.fixture(scope="module")
def effects(lamp):
    """One hardcoded effect and, when the lamp has one, one uploaded script.

    Not the carousel: it shows saved images, and a lamp may have none."""
    r = lamp.get("/api/js")
    assert r.status_code == 200, r.text
    listed = r.json()["effects"]
    hard = [e["name"] for e in listed if e["source"] == "hardcoded" and e["name"] != "carousel"]
    script = [e["name"] for e in listed if e["source"] == "script" and e["name"] != "noop"]
    assert hard, "the lamp lists no hardcoded effect"
    return hard[:1] + script[:1]


@pytest.fixture(scope="module", autouse=True)
def restore(lamp, fade):
    s = _state(lamp)
    current = _current(lamp)
    yield
    _ok(lamp.post("/api/mode", json={"mode": "js"}))
    _ok(lamp.post("/api/color", json={"color": s["color"]}))
    _power(lamp, s["on"])
    if not s["on"]:
        time.sleep(fade[1] + 1.5)
        lamp.post("/api/stop")   # in case the fade-out left the effect running
        if current["current"]:
            _play(lamp, current["current"])   # while off this only selects it
    elif current["playing"]:
        _play(lamp, current["playing"])
    else:
        lamp.post("/api/stop")
    if s["mode"] != "js":
        _ok(lamp.post("/api/mode", json={"mode": s["mode"]}))


@pytest.fixture
def js_mode(lamp):
    _ok(lamp.post("/api/mode", json={"mode": "js"}))


def _since_paint_ms(lamp):
    r = lamp.get("/api/fade/debug")
    assert r.status_code == 200, r.text
    return r.json()["sinceExternalPaintMs"]


def _rendering(lamp):
    """(playing, painted lately). A stopped lamp reports (None, False).

    `fps` is no proof: a script's is a 5 s rolling average that only decays
    after it stops. Instead: nothing has painted the strip for a second (an
    effect paints every ~30 ms, and the fade-out ended over a second ago).
    """
    return _current(lamp)["playing"], _since_paint_ms(lamp) < 1000


def test_off_stops_the_effect(lamp, fade, effects, js_mode):
    failed = []
    for i in range(ROUNDS):
        name = effects[i % len(effects)]
        _power(lamp, True)
        _play(lamp, name)
        time.sleep(2)
        _power(lamp, False)
        time.sleep(fade[1] + 1.5)
        s = _state(lamp)
        assert s["on"] is False
        playing, painting = _rendering(lamp)
        if playing is not None or painting:
            failed.append((i + 1, name, playing, painting))
            lamp.post("/api/stop")
    assert not failed, f"{len(failed)}/{ROUNDS} rounds still rendering after off: {failed}"


def test_on_during_fade_out_keeps_the_effect(lamp, fade, effects, js_mode):
    name = effects[0]
    _power(lamp, True)
    _play(lamp, name)
    time.sleep(1)
    _power(lamp, False)
    time.sleep(0.3)
    _power(lamp, True)
    time.sleep(2)
    assert _state(lamp)["on"] is True
    assert _rendering(lamp) == (name, True)


def test_off_on_off_quickly_ends_stopped(lamp, fade, effects, js_mode):
    name = effects[0]
    _power(lamp, True)
    _play(lamp, name)
    time.sleep(1)
    _power(lamp, False)
    time.sleep(0.3)
    _power(lamp, True)
    time.sleep(0.3)
    _power(lamp, False)
    time.sleep(fade[1] + 1.5)
    assert _state(lamp)["on"] is False
    assert _rendering(lamp) == (None, False)


def test_off_with_no_fade_stops_the_effect(lamp, fade, effects, js_mode):
    _ok(lamp.post("/api/fade", json={"offMs": 0}))
    try:
        for name in effects:
            _power(lamp, True)
            _play(lamp, name)
            time.sleep(2)
            _power(lamp, False)
            time.sleep(1.5)
            assert _state(lamp)["on"] is False
            assert _rendering(lamp) == (None, False), name
    finally:
        _ok(lamp.post("/api/fade", json={"offMs": round(fade[1] * 1000)}))
    assert lamp.get("/api/fade").json()["offMs"] == round(fade[1] * 1000)


def test_api_mode_off_and_on_still_work(lamp, fade):
    colour = [10, 200, 30]
    _power(lamp, True)
    _ok(lamp.post("/api/mode", json={"mode": "api"}))
    _ok(lamp.post("/api/color", json={"color": colour}))
    _power(lamp, False)
    time.sleep(fade[1] + 0.5)
    s = _state(lamp)
    assert s["on"] is False and s["color"] == colour
    _power(lamp, True)
    time.sleep(fade[0] + 0.5)
    s = _state(lamp)
    assert s["on"] is True
    assert s["mode"] == "api"
    assert s["color"] == colour
