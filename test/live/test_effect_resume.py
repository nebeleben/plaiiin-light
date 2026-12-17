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
