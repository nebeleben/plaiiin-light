"""An effect that plays when the lamp restarts plays again afterwards.

The boot code started the player before it had set the effect's name, so
whether the effect came back depended on which of the two was faster (never on
a single-core lamp, where the lamp stayed dark and reported the effect as
current), and it did not know the hardcoded effects at all. Restarts the lamp
once per effect; its mode, power and effect are put back at the end.
"""
import time

import pytest

from test_power_fade import _current, _ok, _state
from test_timed_scenes import _reboot, _until


@pytest.fixture(scope="module")
def kept_effect(lamp):
    state, current = _state(lamp), _current(lamp)["current"]
    yield
    if current:
        lamp.post("/api/play", json={"file": current})
    if state["mode"] in ("api", "js", "frame"):
        lamp.post("/api/mode", json={"mode": state["mode"]})
    lamp.post("/api/power", json={"on": state["on"]})


def _one(lamp, source):
    """An effect of that kind; a hardcoded one without a stored script of the
    same name (a tower may hold a `fire` of its own, which the list hides)."""
    names = [e["name"] for e in lamp.get("/api/js").json()["effects"]
             if e["source"] == source and e["name"] not in ("noop", "carousel", "fire")]
    assert names, f"the lamp lists no {source} effect"
    return names[0]


@pytest.mark.parametrize("source", ["script", "hardcoded"])
def test_the_effect_plays_again_after_a_restart(lamp, kept_effect, source):
    name = _one(lamp, source)
    _ok(lamp.post("/api/power", json={"on": True}))
    _ok(lamp.post("/api/mode", json={"mode": "js"}))
    _ok(lamp.post("/api/play", json={"file": name}))
    time.sleep(1)
    _reboot(lamp)
    s = _until(lamp, lambda s: s["current"] == name and s["fps"] > 0, 10)
    assert s["on"] and s["mode"] == "js" and s["current"] == name and s["fps"] > 0, s


def test_a_lamp_left_off_stays_off_after_a_restart(lamp, kept_effect):
    name = _one(lamp, "script")
    _ok(lamp.post("/api/mode", json={"mode": "js"}))
    _ok(lamp.post("/api/play", json={"file": name}))
    _ok(lamp.post("/api/power", json={"on": False}))
    time.sleep(1.5)
    _reboot(lamp)
    time.sleep(5)
    s = _state(lamp)
    assert s["on"] is False and s["fps"] == 0, s
    assert _current(lamp) == {"current": name, "playing": None}


# An effect asked for by name or by stepping puts the lamp in effect mode,
# from colour mode as from picture mode. Without that the lamp reported colour
# mode while an effect ran, and an effect chosen while it was off was accepted
# and then never shown: switching on brought the colour back.

@pytest.mark.parametrize("mode", ["api", "frame"])
def test_an_effect_chosen_while_off_plays_after_switching_on(lamp, kept_effect, mode):
    name = _one(lamp, "script")
    _ok(lamp.post("/api/mode", json={"mode": mode}))
    _ok(lamp.post("/api/power", json={"on": False}))
    time.sleep(1.5)
    _ok(lamp.post("/api/play", json={"file": name}))
    s = _state(lamp)
    assert s["on"] is False and s["mode"] == "js", s
    assert _current(lamp) == {"current": name, "playing": None}   # selected, not started
    _ok(lamp.post("/api/power", json={"on": True}))
    s = _until(lamp, lambda s: s["current"] == name and s["fps"] > 0, 10)
    assert s["on"] and s["mode"] == "js" and s["current"] == name and s["fps"] > 0, s


def test_playing_an_effect_leaves_colour_mode(lamp, kept_effect):
    name = _one(lamp, "script")
    _ok(lamp.post("/api/power", json={"on": True}))
    _ok(lamp.post("/api/mode", json={"mode": "api"}))
    _ok(lamp.post("/api/play", json={"file": name}))
    s = _until(lamp, lambda s: s["current"] == name and s["fps"] > 0, 10)
    assert s["mode"] == "js" and s["current"] == name and s["fps"] > 0, s
    # Effect mode is what stops the effect when the lamp goes off.
    _ok(lamp.post("/api/power", json={"on": False}))
    time.sleep(2.5)
    assert _current(lamp) == {"current": name, "playing": None}


def test_an_unknown_effect_leaves_colour_mode_alone(lamp, kept_effect):
    _ok(lamp.post("/api/power", json={"on": True}))
    _ok(lamp.post("/api/mode", json={"mode": "api"}))
    assert lamp.post("/api/play", json={"file": "no-such-effect"}).status_code == 404
    assert _state(lamp)["mode"] == "api"


@pytest.mark.parametrize("step", ["next", "prev"])
def test_stepping_effects_leaves_colour_mode(lamp, kept_effect, step):
    _ok(lamp.post("/api/power", json={"on": True}))
    _ok(lamp.post("/api/mode", json={"mode": "api"}))
    name = _ok(lamp.post(f"/api/play/{step}")).json()["playing"]
    s = _until(lamp, lambda s: s["current"] == name, 10)
    assert s["mode"] == "js" and s["current"] == name, s
