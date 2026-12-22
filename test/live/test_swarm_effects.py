"""Effects in a swarm: long names, and changes made on a lamp while it writes
what another member sent.

A name of up to 32 characters travels whole in a swarm packet, and each
member looks up its own copy by that name. Names longer than 27 (effects) or
19 (scenes) characters are stored under packed file names; the first tests
show that a member finds such a copy when the name arrives over the radio: an
effect started on one member, its tune values, a scene (plain and timed), and
an effect copied from one member to the other the way the apps' swarm sync
does it.

The others are about moments when a request and a member's packet meet on
one lamp. While it writes tune values a member sent into its own copy of the
effect (about 0.1 to 0.3 s after the change), a start made on that lamp must
still be announced to the swarm, and the effect must stay readable. And a start
made while the lamp is starting what a member sent must not fail. Changes and
scenes started on both lamps at the same moment must end alike, and none of two
changes to different things may get lost.

Needs two unpaired test lamps, LAMP_HOST and LAMP_HOST2 (skipped otherwise),
and NTP_SERVER for the timed scene. The swarm is a throwaway one, as in
test_timed_swarm.py, whose fixtures this module uses. Everything is stored
under `zz-test-sw...` names and deleted from both lamps after each test.
"""
import os
import threading
import time

import pytest
import requests

from test_timed_swarm import (lamp2, restore, swarm,  # noqa: F401  (fixtures)
                              QUIET, _brief, _heard, _playing, _rx, _state, _timed_doc, _until)

T = 60
PREFIX = "zz-test-sw"
SINWAVE = os.path.join(os.path.dirname(__file__), "..", "..", "effects", "default", "sinwave.js")


def _source(tag):
    """The sine wave effect (it has a `wavelength` tune); `tag` makes two
    versions differ."""
    with open(SINWAVE, "rb") as f:
        return f.read() + b"\n// " + tag.encode() + b"\n"


def _name(length, end="Z"):
    """An effect name of `length` characters using every kind of character."""
    name = (PREFIX + ".Az09_-" + "abcdefghijklmnopqrstuvwxyz")[:length - 1] + end
    assert len(name) == length
    return name


def _auth(lamp):
    return {"Authorization": f"Bearer {lamp.admin_token}"}


def _names(lamp):
    return lamp.get("/api/js").json()["scripts"]


def _tunes(lamp, name):
    r = lamp.get(f"/api/js/{name}/params")
    assert r.status_code == 200, r.text
    return {t["name"]: t["value"] for t in r.json()["items"]}


def _play(lamp, name):
    r = lamp.post("/api/play", json={"file": name})
    assert r.status_code == 200, r.text


def _follows(member, name, rx0, sent=1):
    """The member plays `name` within 3 s of the origin's change."""
    time.sleep(QUIET)
    s = _until([member], lambda st: st[0]["current"] == name, 3)[0]
    assert s["current"] == name and s["mode"] == "js", (_brief([s]), _heard(member, rx0, sent))
    return s


def _both_play(swarm, name):
    """Started on the first lamp only; the second follows it."""
    lamp, lamp2 = swarm
    for _ in range(3):   # a start can be missed by the radio; a second one is a new packet
        if _state(lamp)["current"] != name or _state(lamp2)["current"] != name:
            _play(lamp, name)
            time.sleep(QUIET)
            _until([lamp2], lambda st: st[0]["current"] == name, 2)
    states = [_state(l) for l in swarm]
    assert all(s["current"] == name for s in states), _brief(states)


@pytest.fixture(scope="module")
def other(swarm):
    """A short-named effect both lamps have, to play before and after."""
    lamp, lamp2 = swarm
    both = [n for n in _names(lamp) if n in set(_names(lamp2)) and not n.startswith("zz-test")]
    assert both, "the two lamps need an effect in common"
    return both[0]


@pytest.fixture
def stored(swarm, other):
    """Both lamps on and playing `other`; remembers what a test stores and
    deletes it from both lamps at the end (after going back to `other`, so no
    lamp is left playing a deleted effect)."""
    lamp, lamp2 = swarm
    for l in swarm:
        if not _state(l)["on"]:
            assert l.post("/api/power", json={"on": True}).status_code == 200
    # Effect mode on both: a lamp in another mode announces no effect, and at
    # the join each lamp took the other's mode, whichever came last.
    if any(_state(l)["mode"] != "js" for l in swarm):
        assert lamp.post("/api/mode", json={"mode": "js"}).status_code == 200
        time.sleep(QUIET)
        _until(swarm, lambda st: all(s["mode"] == "js" for s in st), 3)
    _both_play(swarm, other)
    effects, scenes = [], []

    class Stored:
        def effect(self, lamp, name, source):
            effects.append((lamp, name))
            r = requests.put(f"{lamp.base}/api/js/{name}", data=source, timeout=T,
                             headers={**_auth(lamp), "Content-Type": "text/javascript"})
            assert r.status_code == 200, r.text

        def scene(self, lamp, name, doc):
            scenes.append((lamp, name))
            r = lamp.put(f"/api/scenes/{name}", json=doc)
            assert r.status_code == 200, r.text

    try:
        yield Stored()
    finally:
        for l, name in scenes:
            l.delete(f"/api/scenes/{name}")
        time.sleep(QUIET)   # a deleted running scene ends the run on every member
        _both_play(swarm, other)
        for l, name in effects:
            requests.delete(f"{l.base}/api/js/{name}", headers=_auth(l), timeout=T)
        for l in swarm:
            left = [n for n in _names(l) if n.startswith(PREFIX)]
            assert not left, f"{l.base} still holds {left}"


@pytest.mark.parametrize("length", [27, 28, 32])
def test_a_long_named_effect_started_on_one_member_plays_on_both(swarm, stored, other, length):
    """27 is the longest name stored under a plain file name, 28 the first
    packed one, 32 the longest a packet carries. Both directions."""
    lamp, lamp2 = swarm
    name = _name(length)
    for l in swarm:
        stored.effect(l, name, _source("a"))
    for origin, member in ((lamp, lamp2), (lamp2, lamp)):
        rx0 = _rx(member)
        _play(origin, name)
        _follows(member, name, rx0)
        assert member.get("/api/play/current").json() == {"current": name, "playing": name}
        # and back to the short-named one, so the other direction starts fresh
        rx0 = _rx(member)
        _play(origin, other)
        _follows(member, other, rx0)


def test_long_names_that_differ_at_the_end_are_followed_as_two_effects(swarm, stored):
    lamp, lamp2 = swarm
    a, b = _name(32, "a"), _name(32, "b")
    for l in swarm:
        stored.effect(l, a, _source("a"))
        stored.effect(l, b, _source("b"))
    for name in (a, b, a):
        rx0 = _rx(lamp2)
        _play(lamp, name)
        _follows(lamp2, name, rx0)


@pytest.mark.parametrize("length", [28, 32])
def test_tunes_of_a_long_named_effect_reach_the_member(swarm, stored, length):
    lamp, lamp2 = swarm
    name = _name(length)
    for l in swarm:
        stored.effect(l, name, _source("a"))
    rx0 = _rx(lamp2)
    _play(lamp, name)
    _follows(lamp2, name, rx0)
    for origin, member, value in ((lamp, lamp2, 17), (lamp2, lamp, 9)):
        assert _tunes(member, name)["wavelength"] != value
        rx0 = _rx(member)
        r = origin.put(f"/api/js/{name}/params", json={"wavelength": value})
        assert r.status_code == 200, r.text
        time.sleep(QUIET)
        end = time.time() + 3
        while _tunes(member, name)["wavelength"] != value and time.time() < end:
            time.sleep(0.3)
        assert _tunes(member, name)["wavelength"] == value, _heard(member, rx0, 1)
        assert _state(member)["current"] == name


@pytest.mark.parametrize("behind", [0, 1])
def test_a_member_that_missed_a_tune_change_gets_it_with_nothing_else_changed(swarm, stored, behind):
    """It hears nothing from the swarm while the tunes change (POST
    /api/swarm/ping {"deaf": ms}); the swarm's check, 10-15 s after the last
    state packet, brings it the new value."""
    late, origin = swarm[behind], swarm[1 - behind]
    name = _name(28)
    for l in swarm:
        stored.effect(l, name, _source("a"))
    _both_play(swarm, name)
    time.sleep(1.5)
    before = _tunes(late, name)["wavelength"]
    value = 23 if before != 23 else 11
    r = late.post("/api/swarm/ping", json={"deaf": 2500})
    assert r.status_code == 200, r.text
    assert origin.put(f"/api/js/{name}/params", json={"wavelength": value}).status_code == 200
    time.sleep(2.8)
    assert _tunes(late, name)["wavelength"] == before, "the member heard the change"
    end = time.time() + 1.1 + 15 + 2
    while _tunes(late, name)["wavelength"] != value and time.time() < end:
        time.sleep(0.5)
    assert _tunes(late, name)["wavelength"] == value
    assert _tunes(origin, name)["wavelength"] == value
    assert [_state(l)["current"] for l in swarm] == [name, name]


def test_a_long_named_scene_with_a_long_named_effect_activates_on_both(swarm, stored):
    lamp, lamp2 = swarm
    effect, scene = _name(32), (PREFIX + "-scene_Az09" + "abcdefghijklmnopqrstuvwxyz")[:32]
    assert len(scene) == 32
    doc = {"script": effect, "color": [0, 200, 0], "brightness": 70}
    for l in swarm:
        stored.effect(l, effect, _source("a"))
        stored.scene(l, scene, doc)
    rx0 = _rx(lamp2)
    r = lamp.post(f"/api/scenes/{scene}/activate")
    assert r.status_code == 200 and r.json()["timed"] is False, r.text
    time.sleep(QUIET)
    # kind 1 (the scene name), then the state snapshot (the effect name)
    s2 = _until([lamp2], lambda st: st[0]["scene"] == scene and st[0]["brightness"] == 70, 3)[0]
    assert s2["scene"] == scene and s2["current"] == effect, (_brief([s2]), _heard(lamp2, rx0, 2))
    assert s2["color"] == [0, 200, 0] and s2["brightness"] == 70, s2


def test_a_long_named_timed_scene_starts_on_both(swarm, stored):
    """Each member runs its own copy (the brightness differs), found by the
    32-character scene name; the copy plays the 32-character effect."""
    lamp, lamp2 = swarm
    if not os.environ.get("NTP_SERVER"):
        pytest.skip("NTP_SERVER not set")
    effect, scene = _name(32), (PREFIX + "-timed_Az09" + "abcdefghijklmnopqrstuvwxyz")[:32]
    for l, brightness in ((lamp, 90), (lamp2, 160)):
        stored.effect(l, effect, _source("a"))
        stored.scene(l, scene, _timed_doc(effect, brightness))
    rx0 = _rx(lamp2)
    r = lamp.post(f"/api/scenes/{scene}/activate")
    assert r.status_code == 200 and r.json()["timed"] is True, r.text
    time.sleep(QUIET)
    states = _until(swarm, lambda st: all(s["timeline"] for s in st), 2 - QUIET)
    assert all(s["timeline"] for s in states), (_brief(states), _heard(lamp2, rx0, 4))
    states = _until(swarm, _playing, 2)
    assert _playing(states), states
    s1, s2 = states
    assert s1["scene"] == scene and s2["scene"] == scene, _brief(states)
    assert s1["current"] == effect and s2["current"] == effect, _brief(states)
    assert s1["brightness"] == 90 and s2["brightness"] == 160, _brief(states)


def test_a_member_without_the_long_named_effect_keeps_its_own(swarm, stored, other):
    lamp, lamp2 = swarm
    name = _name(32)
    stored.effect(lamp, name, _source("a"))
    before = _state(lamp2)
    assert before["current"] == other, before
    rx0 = _rx(lamp2)
    _play(lamp, name)
    time.sleep(1.5)
    assert _rx(lamp2) - rx0 >= 1, "the second lamp never heard the change"
    after = _state(lamp2)
    assert after["current"] == other and after["mode"] == "js" and after["on"], (before, after)
    assert name not in _names(lamp2)


@pytest.mark.parametrize("length", [28, 32])
def test_a_long_named_effect_is_copied_to_a_member_and_then_followed(swarm, stored, length):
    """What the apps' swarm sync does for a member that lacks an effect: read
    the source and the tune values from one lamp, write both to the other."""
    lamp, lamp2 = swarm
    name = _name(length)
    stored.effect(lamp, name, _source("a"))
    assert lamp.put(f"/api/js/{name}/params", json={"wavelength": 21}).status_code == 200
    assert name in _names(lamp) and name not in _names(lamp2)

    source = lamp.get(f"/api/js/{name}")
    assert source.status_code == 200 and source.content == _source("a")
    tunes = _tunes(lamp, name)
    stored.effect(lamp2, name, source.content)
    assert lamp2.put(f"/api/js/{name}/params", json=tunes).status_code == 200

    assert _names(lamp2).count(name) == 1
    assert lamp2.get(f"/api/js/{name}").content == source.content
    assert _tunes(lamp2, name) == tunes and tunes["wavelength"] == 21
    rx0 = _rx(lamp2)
    _play(lamp, name)
    _follows(lamp2, name, rx0)


def _applied(lamp):
    """Packets from members the lamp has applied since it joined."""
    return lamp.get("/api/swarm/stats").json()["applied"]


def test_a_start_made_while_a_members_tunes_are_written_is_followed(swarm, stored):
    """A tune changed on the second lamp reaches the first ~150 ms later, and
    the first writes it into its copy of the effect. The effect is started on
    the first lamp around that moment, at twelve different delays. Every time
    the start is accepted, the second lamp follows it, and both effects keep
    their own code: the lamp was playing an effect with a tune of the same
    name, whose program must not end up in the started effect's file."""
    lamp, lamp2 = swarm
    name = _name(32)
    for l in swarm:
        stored.effect(l, name, _source("a"))
    mine = sorted(_tunes(lamp, name))
    both = [n for n in _names(lamp) if n in set(_names(lamp2)) and not n.startswith("zz-test")]
    before = next((n for n in both if set(_tunes(lamp, n)) & set(mine)), None)
    assert before, "the two lamps need a common effect with a tune named like one of the test effect's"
    theirs = sorted(_tunes(lamp, before))
    wrong = []
    for i in range(12):
        delay = 0.10 + 0.02 * (i % 6)
        _both_play(swarm, before)
        r = lamp2.put(f"/api/js/{name}/params", json={"wavelength": 10 + i})
        assert r.status_code == 200, r.text
        time.sleep(delay)
        rx0 = _rx(lamp2)
        r = lamp.post("/api/play", json={"file": name})
        time.sleep(QUIET)
        s2 = _until([lamp2], lambda st: st[0]["current"] == name, 3)[0]
        if r.status_code != 200:
            wrong.append((i, delay, f"start answered {r.status_code} {r.text.strip()}"))
        elif s2["current"] != name:
            wrong.append((i, delay, f"not followed: {s2['current']}; {_heard(lamp2, rx0, 1)}"))
        got = _tunes(lamp, name)
        if sorted(got) != mine or sorted(_tunes(lamp, before)) != theirs:
            wrong.append((i, delay, f"tunes of {name}: {sorted(got)}, of {before}: {sorted(_tunes(lamp, before))}"))
            stored.effect(lamp, name, _source("a"))   # the next rounds start from a whole effect
        elif got["wavelength"] != 10 + i:
            wrong.append((i, delay, f"the tune never reached the first lamp: {got}"))
    assert not wrong, wrong


def test_an_effect_stays_readable_while_a_member_changes_its_tunes(swarm, stored):
    """The first lamp rewrites its copy's compiled code for every tune change
    the second lamp sends. Asked for all the while, the code and its tunes
    are there every time, and whole."""
    lamp, lamp2 = swarm
    name = _name(32)
    for l in swarm:
        stored.effect(l, name, _source("a"))
    whole = lamp.get(f"/api/js/{name}.bc")
    assert whole.status_code == 200 and len(whole.content) > 100
    applied0 = _applied(lamp)
    done = threading.Event()

    def change():
        value = 10
        while not done.is_set():
            value = 10 + (value - 9) % 50
            lamp2.put(f"/api/js/{name}/params", json={"wavelength": value})
            time.sleep(0.25)

    changer = threading.Thread(target=change)
    changer.start()
    wrong, asked = [], 0
    try:
        end = time.time() + 10
        while time.time() < end:
            asked += 1
            r = lamp.get(f"/api/js/{name}/params")
            if r.status_code != 200 or len(r.json().get("items", [])) != 5:
                wrong.append(("tunes", r.status_code, r.text.strip()[:80]))
            r = lamp.get(f"/api/js/{name}.bc")
            if r.status_code != 200 or len(r.content) != len(whole.content):
                wrong.append(("code", r.status_code, len(r.content)))
    finally:
        done.set()
        changer.join()
    time.sleep(QUIET)
    writes = _applied(lamp) - applied0
    assert writes >= 10, f"only {writes} tune changes reached the first lamp"
    assert not wrong, (f"{len(wrong)} of {2 * asked} answers wrong during {writes} rewrites", wrong[:10])


def test_two_members_started_within_a_moment_both_start(swarm, stored):
    """An effect started on one lamp reaches the other 0.1 to 0.3 s later. A
    start made on that other lamp just then (an app that starts all lamps one
    after the other) used to meet the half-done one: "play failed", or the
    lamp played one effect and had saved the other as selected. At eight
    delays, three times each, in both directions, script and hardcoded effects.

    With two different effects either may be the one a lamp ends up with: the
    other's packet may arrive just after its own start and is followed like any
    other."""
    lamp, lamp2 = swarm
    listed = lamp.get("/api/js").json()["effects"]
    both = set(_names(lamp2))
    script = [e["name"] for e in listed if e["source"] == "script" and e["name"] in both
              and e["name"] != "noop" and not e["name"].startswith("zz-test")]
    hard = [e["name"] for e in listed if e["source"] == "hardcoded" and e["name"] != "carousel"]
    assert len(script) >= 2 and len(hard) >= 2, (script, hard)
    pairs = [(script[0], script[0]), (script[0], script[1]), (hard[0], hard[1])]
    wrong = []
    for i in range(24):
        delay = (0.16, 0.18, 0.19, 0.20, 0.21, 0.22, 0.24, 0.30)[i % 8]
        first, second = pairs[i % 3]
        one, two = (lamp, lamp2) if i // 3 % 2 else (lamp2, lamp)
        _both_play(swarm, "noop")
        answers = {}

        def start(l, name, after):
            time.sleep(after)
            answers[l] = l.post("/api/play", json={"file": name})

        threads = [threading.Thread(target=start, args=a) for a in ((one, first, 0), (two, second, delay))]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        time.sleep(1.2)
        for l in swarm:
            if answers[l].status_code != 200:
                wrong.append((i, delay, l.base, answers[l].status_code, answers[l].text.strip()))
            s, sel = _state(l), l.get("/api/play/current").json()
            if sel["playing"] not in (first, second) or sel["current"] != sel["playing"] or not s["fps"]:
                wrong.append((i, delay, l.base, (first, second), sel, s["fps"]))
    assert not wrong, wrong


def test_two_members_changed_at_the_same_moment_end_alike(swarm, stored):
    """Two different changes within about 0.1 s, one on each lamp: both had sent
    their own before they heard the other's, and then each took the other's, for
    good (about 1 time in 5). Which of the two counts is up to the lamps, but it
    has to be the same one on both."""
    both = set(_names(swarm[1]))
    first, second = [e["name"] for e in swarm[0].get("/api/js").json()["effects"]
                     if e["source"] == "script" and e["name"] in both
                     and e["name"] != "noop" and not e["name"].startswith("zz-test")][:2]
    changes = [
        ("/api/play", {"file": first}, {"file": second}, lambda s: s["current"]),
        ("/api/color", {"color": [200, 10, 10]}, {"color": [10, 10, 200]}, lambda s: s["color"]),
        ("/api/brightness", {"brightness": 90}, {"brightness": 140}, lambda s: s["brightness"]),
    ]
    _both_play(swarm, "noop")
    before = _state(swarm[0])
    apart = []
    try:
        for i in range(72):
            path, one, two, seen = changes[i % 3]
            delay = (0, 0.02, 0.04, 0.07)[i // 3 % 4]
            if path == "/api/play":
                _both_play(swarm, "noop")
            else:
                swarm[0].post(path, json={"color": [90, 90, 90], "brightness": 60})
            time.sleep(0.9)
            answers = []

            def change(l, body, after):
                time.sleep(after)
                answers.append(l.post(path, json=body).status_code)

            order = (swarm[0], swarm[1]) if i // 12 % 2 else (swarm[1], swarm[0])
            threads = [threading.Thread(target=change, args=a) for a in ((order[0], one, 0), (order[1], two, delay))]
            for t in threads:
                t.start()
            for t in threads:
                t.join()
            assert answers == [200, 200]
            time.sleep(1.6)
            shown = [seen(_state(l)) for l in swarm]
            if shown[0] != shown[1] or shown[0] not in (*one.values(), *two.values()):
                apart.append((path, delay, shown))
    finally:
        swarm[0].post("/api/color", json={"color": before["color"]})
        swarm[0].post("/api/brightness", json={"brightness": before["brightness"]})
        time.sleep(1)
    assert not apart, (f"{len(apart)} of 72", apart)


def test_tunes_changed_at_the_same_moment_end_alike(swarm, stored):
    """Each lamp's tune change went out before it heard the other's, and then
    each took the other's: the two ended swapped. Which one counts is up to the
    lamps, but it has to be the same one on both."""
    name = _name(28)
    for l in swarm:
        stored.effect(l, name, _source("a"))
    _both_play(swarm, name)
    apart = []
    for i in range(24):
        delay = (0, 0.02, 0.04, 0.07)[i % 4]
        assert swarm[0].put(f"/api/js/{name}/params", json={"wavelength": 3}).status_code == 200
        time.sleep(1.2)
        values = (10 + i, 40 + i)
        answers = []

        def change(l, value, after):
            time.sleep(after)
            answers.append(l.put(f"/api/js/{name}/params", json={"wavelength": value}).status_code)

        order = (0, 1) if i // 4 % 2 else (1, 0)
        threads = [threading.Thread(target=change, args=(swarm[order[0]], values[0], 0)),
                   threading.Thread(target=change, args=(swarm[order[1]], values[1], delay))]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        assert answers == [200, 200]
        time.sleep(1.6)
        shown = [_tunes(l, name)["wavelength"] for l in swarm]
        if shown[0] != shown[1] or shown[0] not in values:
            apart.append((delay, order, values, shown))
    assert not apart, (f"{len(apart)} of 24", apart)


def _at_once(*changes):
    """changes: (lamp, path, body, seconds after the start). Each on its own thread."""
    answers = []

    def change(l, path, body, after):
        time.sleep(after)
        answers.append(l.post(path, json=body).status_code)

    threads = [threading.Thread(target=change, args=c) for c in changes]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    assert answers == [200] * len(changes)


def test_a_change_is_not_undone_by_another_lamps_change(swarm, stored):
    """The brightness changed on one lamp, something else on the other within
    0.25 s. A message carries the whole state of its lamp, so the first one to
    arrive put back what had just been changed on the other lamp and was still
    to be sent: one of the two changes was lost in more than half the rounds."""
    both = set(_names(swarm[1]))
    first, second = [e["name"] for e in swarm[0].get("/api/js").json()["effects"]
                     if e["source"] == "script" and e["name"] in both
                     and e["name"] != "noop" and not e["name"].startswith("zz-test")][:2]
    others = [("/api/play", {"file": second}, "current", second),
              ("/api/color", {"color": [10, 10, 200]}, "color", [10, 10, 200]),
              ("/api/power", {"on": True}, "on", True)]
    before = _state(swarm[0])
    lost = []
    try:
        for i in range(36):
            path, body, key, want = others[i % 3]
            delay = (-0.15, -0.08, 0, 0.04, 0.08, 0.15)[i // 3 % 6]     # of the brightness
            one, two = swarm if i // 18 else reversed(swarm)
            one.post("/api/play", json={"file": first})
            one.post("/api/color", json={"color": [90, 90, 90]})
            one.post("/api/brightness", json={"brightness": 50})
            one.post("/api/power", json={"on": path != "/api/power"})
            time.sleep(2.2)
            rx0 = [_rx(l) for l in (one, two)]
            _at_once((one, "/api/brightness", {"brightness": 120}, max(0, delay)), (two, path, body, max(0, -delay)))
            time.sleep(2)
            shown = [(s["brightness"], s[key]) for s in (_state(l) for l in swarm)]
            if shown != [(120, want)] * 2:
                # Frames each lamp received since the changes: whether the
                # radio lost the other lamp's packets or the lamp dropped them.
                heard = {l.base: _rx(l) - r for l, r in zip((one, two), rx0)}
                lost.append((path, delay, shown, "brightness on", one.base, "frames received", heard))
    finally:
        swarm[0].post("/api/power", json={"on": True})
        swarm[0].post("/api/color", json={"color": before["color"]})
        swarm[0].post("/api/brightness", json={"brightness": before["brightness"]})
        time.sleep(2)
    # a message can be missed by the radio, whatever the lamps do about it
    assert len(lost) <= 1, (f"{len(lost)} of 36", lost)


@pytest.mark.parametrize("timed", [False, True])
def test_two_scenes_started_at_the_same_moment_end_as_one(swarm, stored, timed):
    """Both lamps ended with the same look, but only one named its scene."""
    both = set(_names(swarm[1]))
    effects = [e["name"] for e in swarm[0].get("/api/js").json()["effects"]
               if e["source"] == "script" and e["name"] in both
               and e["name"] != "noop" and not e["name"].startswith("zz-test")][:2]
    names = [PREFIX + "one", PREFIX + "two"]
    before = _state(swarm[0])
    for i, name in enumerate(names):
        doc = {"mode": "js", "script": effects[i], "color": [20 + 60 * i, 100, 200], "brightness": 60 + 30 * i}
        if timed:
            doc["cues"] = [{"at": 60, "brightness": 40}]
        for l in swarm:
            stored.scene(l, name, doc)
    apart = []
    try:
        for i in range(14):
            _both_play(swarm, "noop")
            time.sleep(0.5)
            delay = (0, 0.02, 0.05, 0.1, 0.15, 0.2, 0.3)[i % 7]
            one, two = swarm if i // 7 else reversed(swarm)
            _at_once((one, f"/api/scenes/{names[0]}/activate", None, 0),
                     (two, f"/api/scenes/{names[1]}/activate", None, delay))
            time.sleep(2.8)
            shown = [(s["scene"], s["current"], s["brightness"]) for s in (_state(l) for l in swarm)]
            if shown[0] != shown[1] or shown[0] not in [(n, effects[k], 60 + 30 * k) for k, n in enumerate(names)]:
                apart.append((delay, shown))
    finally:
        swarm[0].post("/api/color", json={"color": before["color"]})
        swarm[0].post("/api/brightness", json={"brightness": before["brightness"]})
        time.sleep(1)
    assert len(apart) <= 1, (f"{len(apart)} of 14", apart)
