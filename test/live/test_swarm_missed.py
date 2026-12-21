"""A swarm member that has missed a change.

Radio frames get lost, at times for seconds on one link. A member that had
not heard a change used to put the old value back on every lamp with its next
announcement, whatever that was about: a lamp that had missed "on" switched
the whole swarm off again when a scene was started on it. Now only what was
changed on a lamp spreads from it, and the swarm tells a lamp that is behind
what it missed: with its members' next change, or when the swarm checks,
10-15 s after the last state packet.

A lamp is made to miss a change with POST /api/swarm/ping {"deaf": ms}: it
hears nothing from the swarm for that long.

Needs two unpaired test lamps, LAMP_HOST and LAMP_HOST2 (skipped otherwise).
The swarm is a throwaway one, as in test_timed_swarm.py, whose fixtures this
module uses; the scene is stored under a `zz-test-missed` name and deleted
again.
"""
import threading
import time

import pytest

from test_timed_swarm import lamp2, restore, swarm, _state, _until  # noqa: F401  (fixtures)

DEAF_MS = 2500
# A change is announced within 0.15 s and sent again for 1.1 s after that.
OVER = DEAF_MS / 1000 + 0.3
SETTLED = 2.5
# With nothing else sent, the swarm checks every 10-15 s after the last
# state packet (the change's last copy, 1.1 s after it).
CHECKED = 1.1 + 15 + 2


def _deaf(lamp, ms=DEAF_MS):
    r = lamp.post("/api/swarm/ping", json={"deaf": ms})
    assert r.status_code == 200 and r.json() == {"deaf": ms}, r.text


def _set(lamp, **what):
    for key, value in what.items():
        path = {"on": "/api/power", "brightness": "/api/brightness", "color": "/api/color"}[key]
        r = lamp.post(path, json={key: value})
        assert r.status_code == 200, r.text


def _look(lamp):
    s = _state(lamp)
    return {"on": s["on"], "brightness": s["brightness"], "color": s["color"]}


def _alike(lamps, **want):
    """Waits until every lamp shows `want`; returns what they show."""
    end = time.time() + SETTLED
    while True:
        looks = [_look(l) for l in lamps]
        if all(all(look[k] == v for k, v in want.items()) for look in looks) or time.time() > end:
            return looks
        time.sleep(0.2)


@pytest.fixture
def level(swarm):
    """Both lamps on, at one brightness and colour, and nothing on its way."""
    _set(swarm[0], on=True, brightness=120, color=[200, 100, 50])
    looks = _alike(swarm, on=True, brightness=120, color=[200, 100, 50])
    assert looks[0] == looks[1] == {"on": True, "brightness": 120, "color": [200, 100, 50]}, looks
    time.sleep(1.3)   # the copies sent later are out
    return swarm


@pytest.mark.parametrize("behind", [0, 1])
def test_a_lamp_that_missed_a_change_does_not_put_the_old_value_back(level, behind):
    late, other = level[behind], level[1 - behind]
    _deaf(late)
    _set(other, brightness=60)
    time.sleep(OVER)
    assert _look(late)["brightness"] == 120, "the lamp heard the change"
    # Something else is changed on the lamp that is behind.
    _set(late, color=[10, 20, 250])
    looks = _alike((other, late), brightness=60, color=[10, 20, 250])
    assert looks[0] == {"on": True, "brightness": 60, "color": [10, 20, 250]}, f"the other lamp: {looks[0]}"
    # ... and it has caught up.
    assert looks[1] == looks[0], f"the lamp that was behind: {looks[1]}"


@pytest.mark.parametrize("behind", [0, 1])
def test_a_lamp_that_missed_a_change_gets_it_with_the_members_next_change(level, behind):
    late, other = level[behind], level[1 - behind]
    _deaf(late)
    _set(other, brightness=60)
    time.sleep(OVER)
    assert _look(late)["brightness"] == 120, "the lamp heard the change"
    _set(other, color=[10, 20, 250])
    looks = _alike((other, late), brightness=60, color=[10, 20, 250])
    assert looks[0] == looks[1] == {"on": True, "brightness": 60, "color": [10, 20, 250]}, looks


@pytest.mark.parametrize("behind", [0, 1])
def test_a_lamp_that_missed_a_change_gets_it_with_nothing_else_changed(level, behind):
    late, other = level[behind], level[1 - behind]
    _deaf(late)
    _set(other, brightness=60, color=[10, 20, 250])
    time.sleep(OVER)
    assert _look(late)["brightness"] == 120, "the lamp heard the change"
    end = time.time() + CHECKED
    while _look(late) != {"on": True, "brightness": 60, "color": [10, 20, 250]} and time.time() < end:
        time.sleep(0.5)
    looks = [_look(other), _look(late)]
    assert looks[0] == looks[1] == {"on": True, "brightness": 60, "color": [10, 20, 250]}, looks


@pytest.mark.parametrize("behind", [0, 1])
def test_a_lamp_that_missed_a_scene_start_gets_it_with_nothing_else_changed(level, behind):
    late, other = level[behind], level[1 - behind]
    name = "zz-test-missed"
    try:
        for l in level:
            r = l.put(f"/api/scenes/{name}", json={"mode": "api", "color": [0, 250, 0], "brightness": 90})
            assert r.status_code == 200, r.text
        _deaf(late)
        assert other.post(f"/api/scenes/{name}/activate").status_code == 200
        time.sleep(OVER)
        assert _state(late)["scene"] != name, "the lamp heard the scene start"
        end = time.time() + CHECKED
        while _state(late)["scene"] != name and time.time() < end:
            time.sleep(0.5)
        time.sleep(0.5)
        assert [_state(l)["scene"] for l in level] == [name, name]
        looks = [_look(other), _look(late)]
        assert looks[0] == looks[1] == {"on": True, "brightness": 90, "color": [0, 250, 0]}, looks
    finally:
        for l in level:
            l.delete(f"/api/scenes/{name}")
        time.sleep(1.5)


def test_a_lamp_that_restarted_takes_the_swarms_look(level):
    """It knows of no changes after a start, so the swarm's check brings it
    the look it missed while it was down."""
    from test_timed_scenes import _reboot
    late, other = level[1], level[0]
    _deaf(late)
    _set(other, brightness=60, color=[10, 20, 250])
    time.sleep(OVER)
    assert _look(late)["brightness"] == 120, "the lamp heard the change"
    _reboot(late)
    end = time.time() + CHECKED
    while _look(late) != {"on": True, "brightness": 60, "color": [10, 20, 250]} and time.time() < end:
        time.sleep(0.5)
    looks = [_look(other), _look(late)]
    assert looks[0] == looks[1] == {"on": True, "brightness": 60, "color": [10, 20, 250]}, looks


@pytest.mark.parametrize("behind", [0, 1])
def test_a_change_made_on_a_lamp_that_is_behind_counts(level, behind):
    late, other = level[behind], level[1 - behind]
    _deaf(late)
    _set(other, brightness=60)
    time.sleep(0.5)
    _set(other, brightness=80)
    time.sleep(OVER)
    assert _look(late)["brightness"] == 120, "the lamp heard the changes"
    _set(late, brightness=200)   # the last thing done to a lamp
    looks = _alike((other, late), brightness=200)
    assert [l["brightness"] for l in looks] == [200, 200], looks
    # and the lamps agree from then on, whichever is changed
    time.sleep(1.3)
    _set(other, color=[1, 2, 3])
    looks = _alike((other, late), brightness=200, color=[1, 2, 3])
    assert looks[0] == looks[1] == {"on": True, "brightness": 200, "color": [1, 2, 3]}, looks


@pytest.mark.parametrize("behind", [0, 1])
def test_a_scene_started_on_a_lamp_that_missed_the_switch_on_leaves_the_swarm_on(level, behind):
    """What happened with three lamps: one had not heard "on", and the scene
    started on it switched the others off again."""
    late, other = level[behind], level[1 - behind]
    name = "zz-test-missed"
    try:
        for l in level:
            r = l.put(f"/api/scenes/{name}", json={"mode": "api", "color": [0, 250, 0], "brightness": 90})
            assert r.status_code == 200, r.text
        _set(other, on=False)
        looks = _alike(level, on=False)
        assert [l["on"] for l in looks] == [False, False], looks
        time.sleep(1.3)
        _deaf(late)
        _set(other, on=True)
        time.sleep(OVER)
        assert _look(late)["on"] is False, "the lamp heard the switch-on"
        assert late.post(f"/api/scenes/{name}/activate").status_code == 200
        looks = _alike((other, late), on=True, brightness=90, color=[0, 250, 0])
        assert looks[0] == {"on": True, "brightness": 90, "color": [0, 250, 0]}, f"the other lamp: {looks[0]}"
        assert looks[1] == looks[0], f"the lamp that was behind: {looks[1]}"
        assert [_state(l)["scene"] for l in level] == [name, name]
    finally:
        for l in level:
            l.delete(f"/api/scenes/{name}")
            l.post("/api/power", json={"on": True})
        time.sleep(1.5)


def test_a_change_right_after_scenes_started_at_the_same_moment_is_kept(level):
    """A change made on a lamp within a moment of its scene start that did not
    count was taken for that scene's look, and dropped."""
    names = ["zz-test-missed0", "zz-test-missed1"]
    lost = []
    rounds = 12
    try:
        for i, name in enumerate(names):
            for l in level:
                doc = {"mode": "api", "color": [40 + 100 * i, 250, 0], "brightness": 90 + 40 * i}
                assert l.put(f"/api/scenes/{name}", json=doc).status_code == 200
        for n in range(rounds):
            _set(level[0], brightness=30)
            time.sleep(1.5)
            threads = [threading.Thread(target=lambda i=i: level[i].post(f"/api/scenes/{names[i]}/activate"))
                       for i in range(2)]
            for t in threads:
                t.start()
            for t in threads:
                t.join()
            time.sleep((0.2, 0.3, 0.45)[n % 3])
            changed = level[n % 2]
            want = 200 + n
            _set(changed, brightness=want)
            looks = _alike(level, brightness=want)
            if [l["brightness"] for l in looks] != [want, want]:
                lost.append((n, n % 2, looks))
    finally:
        for l in level:
            for name in names:
                l.delete(f"/api/scenes/{name}")
    # a message can be missed by the radio, whatever the lamps do about it
    assert len(lost) <= 1, (f"{len(lost)} of {rounds}", lost)


@pytest.mark.parametrize("part", ["brightness", "color", "current"])
def test_a_change_on_the_lamp_whose_scene_did_not_count_is_kept(level, part):
    """Two scenes started at the same moment, and then a change on one of the
    lamps. On the lamp whose scene gave way the change was dropped nearly every
    second time: the other scene, followed a moment later, was put over it."""
    names = ["zz-test-missed0", "zz-test-missed1"]
    effects = [{e["name"] for e in l.get("/api/js").json()["effects"] if e["source"] == "script"} for l in level]
    shown_first, effect = sorted(n for n in effects[0] & effects[1] if n != "noop" and not n.startswith("zz-test"))[:2]
    lost = []
    rounds = 14
    try:
        for i, name in enumerate(names):
            for l in level:
                doc = {"mode": "api", "color": [40 + 100 * i, 250, 0], "brightness": 90 + 40 * i}
                if part == "current":
                    doc = {"script": shown_first, "brightness": 90 + 40 * i}
                assert l.put(f"/api/scenes/{name}", json=doc).status_code == 200
        for n in range(rounds):
            _set(level[0], brightness=30)
            time.sleep(1.2)
            threads = [threading.Thread(target=lambda i=i: level[i].post(f"/api/scenes/{names[i]}/activate"))
                       for i in range(2)]
            for t in threads:
                t.start()
            for t in threads:
                t.join()
            delay = (0, 0.05, 0.1, 0.15, 0.2, 0.25, 0.3)[n // 2]
            time.sleep(delay)
            changed = level[n % 2]
            want = {"brightness": 200 + n, "color": [10, n, 240], "current": effect}[part]
            if part == "current":
                assert changed.post("/api/play", json={"file": effect}).status_code == 200
            else:
                _set(changed, **{part: want})
            time.sleep(1.8)
            states = [_state(l) for l in level]
            shown = [s[part] for s in states]
            # An effect chosen since ends the scene; the rest goes with it.
            in_scene = [s["scene"] for s in states]
            if shown != [want] * 2 or in_scene[0] != in_scene[1] or bool(in_scene[0]) == (part == "current"):
                lost.append((delay, n % 2, shown, in_scene))
    finally:
        for l in level:
            for name in names:
                l.delete(f"/api/scenes/{name}")
    # a message can be missed by the radio, whatever the lamps do about it
    assert len(lost) <= 1, (f"{len(lost)} of {rounds}", lost)
