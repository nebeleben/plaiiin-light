"""Timed scenes: a scene document may carry cues, a loop and a fade.

Pins what the lamp stores, which documents it refuses (exact messages), that a
save without cue keys keeps the stored timeline, and that 4 KB documents save,
list and are refused one byte over. The second half plays timed scenes and
watches `timeline` in GET /api/state.

Every test stores under a `tl-...` name; the fixture deletes them again, also
when a test fails (deleting the running scene ends its run). The playing tests
put the lamp's power, colour, brightness, effect and the first effect's tunes
back at the end.
"""
import contextlib
import json
import os
import time

import pytest
import requests

TIMEOUT = 10
LIMIT = 4096


@pytest.fixture
def scenes(lamp):
    """Remembers every name a test stores and deletes them at the end."""
    names = []

    class Scenes:
        def put(self, name, doc):
            if name not in names:
                names.append(name)
            return lamp.put(f"/api/scenes/{name}", json=doc)

        def put_raw(self, name, text):
            """Exact bytes, so a size test is not at the mercy of json.dumps spacing."""
            if name not in names:
                names.append(name)
            return requests.put(f"{lamp.base}/api/scenes/{name}",
                                data=text.encode(),
                                headers={"Authorization": f"Bearer {lamp.admin_token}",
                                         "Content-Type": "application/json"},
                                timeout=TIMEOUT)

        def get(self, name):
            return lamp.get(f"/api/scenes/{name}")

    try:
        yield Scenes()
    finally:
        for n in names:
            lamp.delete(f"/api/scenes/{n}")


@pytest.fixture(scope="module")
def effects(lamp):
    r = lamp.get("/api/js")
    assert r.status_code == 200, r.text
    names = r.json()["scripts"]
    assert len(names) >= 2, "the lamp needs two effects to build timed scenes"
    # The first effect with tunes (the tune tests glide one); the listing order
    # changes, e.g. after an OTA, so the first effect listed may have none.
    a = next((n for n in names if _tunes(lamp, n)), names[0])
    return a, next(n for n in names if n != a)


def _is_error(r, message):
    """The scene routes answer 400 {"error": text, "code": 400}, exactly."""
    return r.status_code == 400 and r.json() == {"error": message, "code": 400}


def _timed(a, b):
    return {"script": a, "color": [255, 140, 40], "brightness": 120,
            "fade": 2, "loop": 3600,
            "cues": [{"at": 20, "fade": 3, "script": b},
                     {"at": 1800, "fade": 600, "color": [40, 80, 255]}]}


def test_stores_and_returns_a_timed_scene(scenes, effects):
    doc = _timed(*effects)
    assert scenes.put("tl-store", doc).status_code == 200
    got = scenes.get("tl-store").json()
    for key in ("cues", "loop", "fade"):
        assert got[key] == doc[key]
    assert got["script"] == doc["script"]


def test_times_are_kept_to_a_tenth_of_a_second(scenes, effects):
    a, b = effects
    r = scenes.put("tl-tenth", {"script": a, "cues": [{"at": 1.5, "script": b}]})
    assert r.status_code == 200, r.text
    assert scenes.get("tl-tenth").json()["cues"][0]["at"] == 1.5


def _many_tunes(n):
    return {f"t{i:02d}": i for i in range(n)}


def _bad_rows():
    # (id, document builder taking the two effect names, expected message)
    cues = "cues must be an array of at most 16 objects"
    at = "cue.at must be a number above 0 and at most 86400"
    rise = "cue times must rise"
    fade = "fade must be a number from 0 to 3600"
    loop = "loop must be a number from 1 to 3600"
    inside = "a cue must start before the loop ends and finish fading by then"
    scene_fade = "fade on the scene needs loop and must end before the first cue"
    needs = "a cue with params needs its script"
    tunes = "at most 16 tunes per look"
    name = "name too long"
    return [
        ("cues-not-array", lambda a, b: {"cues": "x"}, cues),
        ("too-many-cues", lambda a, b: {"cues": [{"at": i + 1} for i in range(17)]}, cues),
        ("cue-not-object", lambda a, b: {"cues": [5]}, cues),
        ("at-missing", lambda a, b: {"cues": [{"script": b}]}, at),
        ("at-not-number", lambda a, b: {"cues": [{"at": "5"}]}, at),
        ("at-zero", lambda a, b: {"cues": [{"at": 0}]}, at),
        ("at-too-big", lambda a, b: {"cues": [{"at": 86401}]}, at),
        ("at-equal", lambda a, b: {"cues": [{"at": 10}, {"at": 10}]}, rise),
        ("at-descending", lambda a, b: {"cues": [{"at": 20}, {"at": 10}]}, rise),
        ("cue-fade-text", lambda a, b: {"cues": [{"at": 5, "fade": "x"}]}, fade),
        ("cue-fade-negative", lambda a, b: {"cues": [{"at": 5, "fade": -1}]}, fade),
        ("cue-fade-too-long", lambda a, b: {"cues": [{"at": 5, "fade": 3601}]}, fade),
        ("scene-fade-text", lambda a, b: {"loop": 60, "fade": "x", "cues": [{"at": 30}]}, fade),
        ("scene-fade-too-long", lambda a, b: {"loop": 3600, "fade": 3601, "cues": [{"at": 3599}]}, fade),
        ("loop-text", lambda a, b: {"loop": "x", "cues": [{"at": 5}]}, loop),
        ("loop-zero", lambda a, b: {"loop": 0, "cues": [{"at": 5}]}, loop),
        ("loop-too-long", lambda a, b: {"loop": 3601, "cues": [{"at": 5}]}, loop),
        ("cue-at-loop", lambda a, b: {"loop": 60, "cues": [{"at": 60}]}, inside),
        ("cue-fade-past-loop", lambda a, b: {"loop": 60, "cues": [{"at": 50, "fade": 20}]}, inside),
        ("scene-fade-without-loop", lambda a, b: {"fade": 2, "cues": [{"at": 5}]}, scene_fade),
        ("scene-fade-past-first-cue", lambda a, b: {"loop": 100, "fade": 10, "cues": [{"at": 5}]}, scene_fade),
        ("params-without-script", lambda a, b: {"cues": [{"at": 5, "params": {"speed": 1}}]}, needs),
        ("params-with-image", lambda a, b: {"cues": [{"at": 5, "image": "img-001", "params": {"speed": 1}}]}, needs),
        ("tunes-in-cue", lambda a, b: {"cues": [{"at": 5, "script": b, "params": _many_tunes(17)}]}, tunes),
        ("tunes-in-start-look", lambda a, b: {"script": a, "params": _many_tunes(17), "loop": 60}, tunes),
        ("script-name-49", lambda a, b: {"cues": [{"at": 5, "script": "s" * 49}]}, name),
        ("image-name-49", lambda a, b: {"cues": [{"at": 5, "image": "i" * 49}]}, name),
        ("tune-name-33", lambda a, b: {"cues": [{"at": 5, "script": b, "params": {"t" * 33: 1}}]}, name),
        ("cue-brightness", lambda a, b: {"cues": [{"at": 5, "brightness": 300}]}, "brightness must be 0..255"),
        ("cue-color", lambda a, b: {"cues": [{"at": 5, "color": [1, 2]}]}, "color must be [r,g,b]"),
        ("cue-script-type", lambda a, b: {"cues": [{"at": 5, "script": 7}]}, "script must be a string"),
    ]


@pytest.mark.parametrize("make,message", [(m, t) for _, m, t in _bad_rows()],
                         ids=[i for i, _, _ in _bad_rows()])
def test_validation_messages(scenes, effects, make, message):
    r = scenes.put("tl-bad", make(*effects))
    assert _is_error(r, message), (r.status_code, r.text)
    assert scenes.get("tl-bad").status_code == 404, "a refused document must not be stored"


def test_put_without_timeline_keys_keeps_the_timeline(scenes, effects):
    doc = _timed(*effects)
    assert scenes.put("tl-keep", doc).status_code == 200
    assert scenes.put("tl-keep", {"brightness": 90}).status_code == 200
    got = scenes.get("tl-keep").json()
    assert got["brightness"] == 90
    assert "script" not in got and "color" not in got, "the plain fields are replaced"
    for key in ("cues", "loop", "fade"):
        assert got[key] == doc[key]


def test_longest_names_are_accepted(scenes):
    doc = {"script": "s" * 48, "cues": [{"at": 5, "script": "c" * 48, "params": {"t" * 32: 1}},
                                        {"at": 9, "image": "i" * 48}]}
    r = scenes.put("tl-names", doc)
    assert r.status_code == 200, r.text
    assert scenes.get("tl-names").json() == doc


def test_put_without_timeline_keys_keeps_a_large_timeline(scenes, effects):
    text = _big(effects[0], 4000)
    assert scenes.put_raw("tl-keepbig", text).status_code == 200
    assert scenes.put("tl-keepbig", {"brightness": 90}).status_code == 200
    got = scenes.get("tl-keepbig").json()
    assert got["brightness"] == 90
    assert got["cues"] == json.loads(text)["cues"] and len(got["cues"]) == 16


def test_empty_cues_removes_the_timeline(scenes, effects):
    assert scenes.put("tl-empty", _timed(*effects)).status_code == 200
    assert scenes.put("tl-empty", {"brightness": 90, "cues": []}).status_code == 200
    got = scenes.get("tl-empty").json()
    assert got == {"brightness": 90}
    # and a later plain save has nothing to keep
    assert scenes.put("tl-empty", {"brightness": 80}).status_code == 200
    assert scenes.get("tl-empty").json() == {"brightness": 80}


def test_plain_scene_unchanged(scenes):
    assert scenes.put("tl-plain", {"color": [1, 2, 3]}).status_code == 200
    assert scenes.get("tl-plain").json() == {"color": [1, 2, 3]}
    # the tune limit belongs to timed scenes only
    r = scenes.put("tl-plain", {"script": "x", "params": _many_tunes(20)})
    assert r.status_code == 200, r.text
    assert len(scenes.get("tl-plain").json()["params"]) == 20


def test_empty_cues_alone_is_a_plain_scene(scenes, effects):
    """"cues": [] without loop and fade is a plain document (the apps send it
    with every plain scene): no timeline rule applies to it, and a stored
    timeline is removed."""
    assert scenes.put("tl-plain-cues", _timed(*effects)).status_code == 200
    r = scenes.put("tl-plain-cues", {"script": "x", "params": _many_tunes(17), "cues": []})
    assert r.status_code == 200, r.text
    assert scenes.get("tl-plain-cues").json() == {"script": "x", "params": _many_tunes(17)}
    r = scenes.put("tl-plain-cues", {"script": "s" * 60, "cues": []})
    assert r.status_code == 200, r.text
    # a fade without a loop is still refused
    r = scenes.put("tl-plain-cues", {"fade": 2, "cues": []})
    assert _is_error(r, "fade on the scene needs loop and must end before the first cue"), r.text


def _big(effect, size):
    """A compact document of 16 cues padded with tunes to exactly `size` bytes."""
    cues = [{"at": 10 * (i + 1), "script": effect, "params": {}} for i in range(16)]
    k = 0
    doc = {"script": effect, "loop": 3600, "cues": cues, "note": ""}

    def text():
        return json.dumps(doc, separators=(",", ":"))

    while len(text()) < size - 60:
        cue = cues[k % 16]
        if len(cue["params"]) < 16:
            cue["params"][f"tune{k:03d}"] = k
        k += 1
    doc["note"] = "x" * (size - len(text()))
    out = text()
    assert len(out) == size
    return out


def test_large_documents(lamp, scenes, effects):
    a = effects[0]
    text = _big(a, 4000)
    r = scenes.put_raw("tl-big-0", text)
    assert r.status_code == 200, r.text
    assert scenes.get("tl-big-0").json() == json.loads(text)
    text = _big(a, LIMIT)
    for i in range(8):
        r = scenes.put_raw(f"tl-big-{i}", text)
        assert r.status_code == 200, f"{i}: {r.text}"
    r = lamp.get("/api/scenes")
    assert r.status_code == 200
    listed = {e["name"]: e["scene"] for e in r.json()["scenes"]}
    for i in range(8):
        assert listed[f"tl-big-{i}"] == json.loads(text)
    r = scenes.put_raw("tl-big-over", _big(a, LIMIT + 1))
    assert _is_error(r, "body missing or too large"), (r.status_code, r.text)
    assert scenes.get("tl-big-over").status_code == 404


def test_save_that_grows_past_the_limit_is_refused(scenes, effects):
    a = effects[0]
    near = json.loads(_big(a, LIMIT))
    near["note"] = ""
    # the timeline alone is a little under the limit; a plain save that brings
    # more fields than fit beside it is refused, and the stored scene stays
    assert scenes.put_raw("tl-grow", json.dumps(near, separators=(",", ":"))).status_code == 200
    r = scenes.put("tl-grow", {"note": "y" * 300})
    assert _is_error(r, "scene too large"), (r.status_code, r.text)
    assert "cues" in scenes.get("tl-grow").json()


def test_api_reports_timed_scenes(lamp):
    r = lamp.get("/api")
    assert r.status_code == 200
    assert isinstance(r.json()["timedScenes"], bool)


# ---------- playing --------------------------------------------------------


def _state(lamp):
    r = lamp.get("/api/state")
    assert r.status_code == 200, r.text
    return r.json()


def _activate(lamp, name):
    r = lamp.post(f"/api/scenes/{name}/activate")
    assert r.status_code == 200, r.text


def _tunes(lamp, effect):
    r = lamp.get(f"/api/js/{effect}/params")
    assert r.status_code == 200, r.text
    return r.json()["items"]


@pytest.fixture(scope="module")
def restore(lamp, effects):
    """Puts back what the playing tests change: tunes, colour, brightness,
    effect or mode, power."""
    s = _state(lamp)
    current = lamp.get("/api/play/current").json().get("current")
    tunes = {t["name"]: t["value"] for t in _tunes(lamp, effects[0])}
    yield
    lamp.put(f"/api/js/{effects[0]}/params", json=tunes)
    lamp.post("/api/color", json={"color": s["color"]})
    lamp.post("/api/brightness", json={"brightness": s["brightness"]})
    if s["mode"] == "js" and current:
        lamp.post("/api/play", json={"file": current})
    elif s["mode"] in ("api", "js", "frame"):
        lamp.post("/api/mode", json={"mode": s["mode"]})
    lamp.post("/api/power", json={"on": s["on"]})


@pytest.fixture
def on(lamp, restore):
    assert lamp.post("/api/power", json={"on": True}).status_code == 200


def _watch(lamp, seconds, every=0.15):
    """States polled for `seconds`."""
    out, end = [], time.time() + seconds
    while time.time() < end:
        out.append(_state(lamp))
        time.sleep(every)
    return out


def test_run_once_moves_and_ends(lamp, scenes, effects, on):
    a, _ = effects
    doc = {"script": a, "brightness": 20, "cues": [{"at": 1, "fade": 2, "brightness": 220}]}
    assert scenes.put("tl-once", doc).status_code == 200
    _activate(lamp, "tl-once")
    seen = []
    end = time.time() + 6
    while time.time() < end:
        s = _state(lamp)
        if s["timeline"] is None:
            break
        assert s["scene"] == "tl-once"
        assert s["timeline"]["len"] == 3 and s["timeline"]["loop"] is False
        seen.append((s["timeline"]["pos"], s["brightness"]))
        time.sleep(0.1)
    positions = [p for p, _ in seen]
    assert len(positions) > 5 and positions == sorted(positions) and positions[-1] > positions[0], seen
    assert any(40 < b < 200 for _, b in seen), f"no value in between: {seen}"
    s = _state(lamp)
    assert s["timeline"] is None, s
    assert s["scene"] == "tl-once"
    assert s["brightness"] == 220


def test_loop_reports_position_by_clock(lamp, scenes, effects):
    if not os.environ.get("NTP_SERVER"):
        pytest.skip("NTP_SERVER not set")
    if not lamp.get("/api/ntp").json().get("synced"):
        pytest.skip("the lamp has no time")
    a, _ = effects
    assert scenes.put("tl-clock", {"script": a, "loop": 10, "cues": [{"at": 5, "brightness": 100}]}).status_code == 200
    _activate(lamp, "tl-clock")
    positions = []
    for _ in range(3):
        t0 = time.time()
        s = _state(lamp)
        t1 = time.time()
        now = lamp.get("/api/ntp").json()["now"]
        t2 = time.time()
        # the lamp's clock at the moment it answered the state request
        at_state = now / 1000.0 - ((t1 + t2) / 2 - (t0 + t1) / 2)
        diff = (s["timeline"]["pos"] - at_state % 10 + 5) % 10 - 5
        assert abs(diff) <= 0.3, (s["timeline"], now)
        assert s["timeline"]["loop"] is True and s["timeline"]["len"] == 10
        positions.append(s["timeline"]["pos"])
        time.sleep(0.7)
    # pos comes to the millisecond: not every reading is a multiple of 0.1 s
    assert any(round(p * 1000) % 100 != 0 for p in positions), positions


def _gliding(a, tune):
    """A 6 s loop whose colour, brightness and one tune glide from 1 s to 5 s."""
    return {"script": a, "brightness": 50, "color": [200, 0, 0], "params": {tune["name"]: tune["min"]},
            "loop": 6, "cues": [{"at": 1, "fade": 4, "brightness": 200, "color": [0, 0, 200],
                                 "script": a, "params": {tune["name"]: tune["max"]}}]}


def _manual_changes():
    # (id, apply(lamp, a, b, tune), still_there(lamp, state, a, b, tune))
    def tune_value(lamp, a, tune):
        return next(t["value"] for t in _tunes(lamp, a) if t["name"] == tune["name"])
    mid = lambda t: round((t["min"] + t["max"]) / 2, 2)
    return [
        ("colour", lambda lamp, a, b, t: lamp.post("/api/color", json={"color": [10, 200, 30]}),
         lambda lamp, s, a, b, t: s["color"] == [10, 200, 30]),
        ("brightness", lambda lamp, a, b, t: lamp.post("/api/brightness", json={"brightness": 77}),
         lambda lamp, s, a, b, t: s["brightness"] == 77),
        ("effect", lambda lamp, a, b, t: lamp.post("/api/play", json={"file": b}),
         lambda lamp, s, a, b, t: s["current"] == b),
        ("mode", lambda lamp, a, b, t: lamp.post("/api/mode", json={"mode": "api"}),
         lambda lamp, s, a, b, t: s["mode"] == "api" and s["current"] is None),
        ("tune", lambda lamp, a, b, t: lamp.put(f"/api/js/{a}/params", json={t["name"]: mid(t)}),
         lambda lamp, s, a, b, t: abs(tune_value(lamp, a, t) - mid(t)) < 1e-3),
    ]


@pytest.mark.parametrize("change,still_there", [(c, k) for _, c, k in _manual_changes()],
                         ids=[i for i, _, _ in _manual_changes()])
def test_manual_change_ends_the_run(lamp, scenes, effects, on, change, still_there):
    a, b = effects
    tunes = _tunes(lamp, a)
    if not tunes:
        pytest.skip("no effect on the lamp has tunes")
    tune = tunes[0]
    assert scenes.put("tl-manual", _gliding(a, tune)).status_code == 200
    _activate(lamp, "tl-manual")
    time.sleep(1.5)   # inside the glide
    assert _state(lamp)["timeline"] is not None
    r = change(lamp, a, b, tune)
    assert r.status_code == 200, r.text
    s = _state(lamp)
    assert s["timeline"] is None and s["scene"] is None, s
    time.sleep(2)
    s = _state(lamp)
    assert s["timeline"] is None
    assert still_there(lamp, s, a, b, tune), s


def test_power_does_not_end_the_run(lamp, scenes, effects, on):
    a, _ = effects
    assert scenes.put("tl-power", {"script": a, "cues": [{"at": 8, "brightness": 90}]}).status_code == 200
    _activate(lamp, "tl-power")
    assert lamp.post("/api/power", json={"on": False}).status_code == 200
    s1 = _state(lamp)
    assert s1["on"] is False and s1["timeline"] is not None and s1["scene"] == "tl-power"
    time.sleep(1)
    s2 = _state(lamp)
    assert s2["timeline"] is not None and s2["timeline"]["pos"] > s1["timeline"]["pos"]
    assert lamp.post("/api/power", json={"on": True}).status_code == 200
    time.sleep(1)
    s3 = _state(lamp)
    assert s3["on"] is True and s3["scene"] == "tl-power"
    assert s3["timeline"]["pos"] > s2["timeline"]["pos"]
    assert s3["current"] == a, "switched on again, the lamp shows the timeline's effect"


def test_power_ends_a_run_that_sets_power(lamp, scenes, effects, on):
    a, _ = effects
    doc = {"script": a, "cues": [{"at": 1, "on": True}, {"at": 8, "brightness": 60}]}
    assert scenes.put("tl-sets-power", doc).status_code == 200
    _activate(lamp, "tl-sets-power")
    assert _state(lamp)["timeline"] is not None
    assert lamp.post("/api/power", json={"on": False}).status_code == 200
    s = _state(lamp)
    assert s["timeline"] is None and s["scene"] is None and s["on"] is False, s
    time.sleep(1.5)   # past the cue that would switch it on
    assert _state(lamp)["on"] is False


def test_lamp_stays_dark_when_the_timeline_switches_effect(lamp, scenes, effects, on):
    a, b = effects
    doc = {"script": a, "cues": [{"at": 1.5, "script": b}, {"at": 3, "brightness": 70}]}
    assert scenes.put("tl-dark", doc).status_code == 200
    _activate(lamp, "tl-dark")
    assert lamp.post("/api/power", json={"on": False}).status_code == 200
    states = _watch(lamp, 4)
    assert all(s["on"] is False for s in states), [s["on"] for s in states]
    assert any(s["timeline"] and s["timeline"]["pos"] > 1.5 for s in states)
    s = _state(lamp)
    assert s["on"] is False and s["timeline"] is None
    assert lamp.get("/api/play/current").json()["current"] == b, "the final look is saved"


def test_missing_effect_in_a_cue_is_skipped(lamp, scenes, effects, on):
    a, _ = effects
    doc = {"script": a, "brightness": 30,
           "cues": [{"at": 1, "script": "no-such-effect", "brightness": 150}, {"at": 3, "brightness": 60}]}
    assert scenes.put("tl-missing", doc).status_code == 200
    _activate(lamp, "tl-missing")
    time.sleep(2)
    s = _state(lamp)
    assert s["timeline"] is not None and s["scene"] == "tl-missing", s
    assert s["brightness"] == 150 and s["current"] == a, s
    time.sleep(1.5)
    s = _state(lamp)
    assert s["timeline"] is None and s["scene"] == "tl-missing", s
    assert s["brightness"] == 60 and s["current"] == a, s


@pytest.fixture
def kept(lamp):
    """Puts back power, mode, effect, colour and brightness after one test."""
    s = _state(lamp)
    current = lamp.get("/api/play/current").json().get("current")
    yield
    lamp.post("/api/color", json={"color": s["color"]})
    lamp.post("/api/brightness", json={"brightness": s["brightness"]})
    if s["mode"] == "js" and current:
        lamp.post("/api/play", json={"file": current})
    elif s["mode"] in ("api", "js", "frame"):
        lamp.post("/api/mode", json={"mode": s["mode"]})
    lamp.post("/api/power", json={"on": s["on"]})


def test_missing_start_effect_is_refused(lamp, scenes, effects, kept):
    doc = {"script": "tl-no-such-effect", "loop": 10, "cues": [{"at": 2, "brightness": 80}]}
    assert scenes.put("tl-no-start", doc).status_code == 200
    before = _state(lamp)
    r = lamp.post("/api/scenes/tl-no-start/activate")
    assert r.status_code == 404 and r.json() == {"error": "no such script", "code": 404}, r.text
    s = _state(lamp)
    assert s["timeline"] is None and s["scene"] != "tl-no-start", s
    assert s["scene"] == before["scene"], "the current scene is unchanged"


def test_colour_only_timeline_shows_on_a_colour_mode_lamp(lamp, scenes, kept):
    # The LEDs themselves cannot be read back (GET /api/frame returns the
    # stored frame, not the pixels), so this checks what the lamp reports.
    assert lamp.post("/api/power", json={"on": True}).status_code == 200
    assert lamp.post("/api/mode", json={"mode": "api"}).status_code == 200
    assert lamp.post("/api/color", json={"color": [10, 20, 30]}).status_code == 200
    doc = {"color": [200, 0, 0], "loop": 6, "cues": [{"at": 1, "fade": 2, "color": [0, 0, 200]}]}
    assert scenes.put("tl-colour", doc).status_code == 200
    _activate(lamp, "tl-colour")
    states = _watch(lamp, 6.5)
    assert all(s["timeline"] is not None and s["scene"] == "tl-colour" for s in states), states[-1]
    assert all(s["mode"] == "api" for s in states), [s["mode"] for s in states]
    colours = [tuple(s["color"]) for s in states]
    assert (10, 20, 30) not in colours, "the timeline's colour shows"
    assert any(20 < r < 180 and 20 < b < 180 for r, _, b in colours), f"no glide: {colours}"
    late = [tuple(s["color"]) for s in states if 3.3 <= s["timeline"]["pos"] <= 5.7]
    assert late and all(c == (0, 0, 200) for c in late), late


def test_power_cycle_during_a_keep_run_resumes_the_effect(lamp, scenes, effects, kept):
    a, _ = effects
    assert lamp.post("/api/power", json={"on": True}).status_code == 200
    assert lamp.post("/api/play", json={"file": a}).status_code == 200
    assert lamp.post("/api/mode", json={"mode": "js"}).status_code == 200
    s = _state(lamp)
    assert s["mode"] == "js" and s["current"] == a, s
    doc = {"brightness": 100, "loop": 6, "cues": [{"at": 2, "brightness": 160}, {"at": 4, "brightness": 90}]}
    assert scenes.put("tl-keep", doc).status_code == 200
    _activate(lamp, "tl-keep")
    assert lamp.post("/api/power", json={"on": False}).status_code == 200
    time.sleep(2)   # past the fade, the effect is stopped
    assert lamp.post("/api/power", json={"on": True}).status_code == 200
    end, s = time.time() + 3, None
    while time.time() < end:
        s = _state(lamp)
        if s["fps"] > 0 and s["current"] == a:
            break
        time.sleep(0.2)
    assert s["fps"] > 0 and s["current"] == a, s
    assert s["timeline"] is not None and s["scene"] == "tl-keep", s


def test_saving_or_deleting_the_running_scene_ends_it(lamp, scenes, effects, on):
    a, b = effects
    doc = {"script": a, "loop": 6, "cues": [{"at": 3, "script": b}]}
    assert scenes.put("tl-edit", doc).status_code == 200
    _activate(lamp, "tl-edit")
    assert _state(lamp)["timeline"] is not None
    assert scenes.put("tl-edit", doc).status_code == 200
    assert _state(lamp)["timeline"] is None
    _activate(lamp, "tl-edit")
    assert _state(lamp)["timeline"] is not None
    assert lamp.delete("/api/scenes/tl-edit").status_code == 200
    s = _state(lamp)
    assert s["timeline"] is None and s["scene"] is None, s


def test_capture_onto_a_timed_scene_is_refused(lamp, scenes, effects, on):
    """Capture writes the live look as the whole document: onto a scene with a
    timeline it answers 409, writes nothing and leaves the run playing."""
    a, b = effects
    assert scenes.put("tl-cap", {"script": a, "loop": 6, "cues": [{"at": 3, "script": b}]}).status_code == 200
    stored = scenes.get("tl-cap").json()
    _activate(lamp, "tl-cap")
    assert _state(lamp)["timeline"] is not None
    r = lamp.post("/api/scenes/tl-cap/capture")
    assert r.status_code == 409, (r.status_code, r.text)
    assert r.json() == {"error": "scene has a timeline: capture to a new name", "code": 409}
    assert scenes.get("tl-cap").json() == stored
    s = _state(lamp)
    assert s["timeline"] is not None and s["scene"] == "tl-cap", s
    # a run-once timeline (cues, no loop) is protected too
    assert scenes.put("tl-cap-once", {"script": a, "cues": [{"at": 3, "script": b}]}).status_code == 200
    assert lamp.post("/api/scenes/tl-cap-once/capture").status_code == 409


def test_capture_onto_a_plain_scene_still_works(lamp, scenes, on):
    assert scenes.put("tl-cap-plain", {"color": [1, 2, 3]}).status_code == 200
    r = lamp.post("/api/scenes/tl-cap-plain/capture")
    assert r.status_code == 200 and r.json()["status"] == "ok", r.text
    assert scenes.get("tl-cap-plain").json() == r.json()["scene"]


def test_activating_a_plain_scene_ends_the_run(lamp, scenes, effects, on):
    a, b = effects
    assert scenes.put("tl-run", {"script": a, "loop": 6, "cues": [{"at": 3, "script": b}]}).status_code == 200
    assert scenes.put("tl-plain-after", {"brightness": 90}).status_code == 200
    _activate(lamp, "tl-run")
    assert _state(lamp)["timeline"] is not None
    _activate(lamp, "tl-plain-after")
    s = _state(lamp)
    assert s["timeline"] is None and s["brightness"] == 90, s
    time.sleep(3.5)   # past the cue the stopped run would have played
    assert _state(lamp)["timeline"] is None


def test_failed_takeover_leaves_no_scene_current(lamp, scenes, effects, on):
    """A plain scene whose effect is missing ends the run and then fails: the
    lamp no longer names the timed scene it stopped playing."""
    a, _ = effects
    assert scenes.put("tl-stopped", {"script": a, "loop": 60, "cues": [{"at": 30, "brightness": 50}]}).status_code == 200
    assert scenes.put("tl-missing", {"script": "tl-no-such-effect"}).status_code == 200
    _activate(lamp, "tl-stopped")
    assert _state(lamp)["timeline"] is not None
    r = lamp.post("/api/scenes/tl-missing/activate")
    assert r.status_code == 404, r.text
    s = _state(lamp)
    assert s["timeline"] is None and s["scene"] is None, s


def _writes(lamp):
    """NVS and file writes since boot."""
    r = lamp.get("/api/debug/writes")
    assert r.status_code == 200, r.text
    return {k: r.json()[k] for k in ("nvs", "files")}


def _effect_lag(lamp):
    """ms the running effect's clock is behind the timeline's (None: no effect up)."""
    r = lamp.get("/api/debug/writes")
    assert r.status_code == 200, r.text
    return r.json()["effectLag"]


def test_an_effect_put_up_by_a_run_is_on_the_timelines_clock(lamp, scenes, on):
    """An effect a timed scene puts up runs on the timeline's clock from the
    first frame, so the same effect is at the same place on every lamp. It
    once took its clock when it had loaded (about 45 ms late at a cue that
    cuts to a script effect, after the one before had stopped) or at its next
    frame (up to 57 ms late when it was already running). The effect's clock
    counts in 10 ms ticks, so up to that much either way is nothing."""
    names = lamp.get("/api/js").json()["scripts"]
    script = next((n for n in ("blaze", "shootingstar", "count") if n in names), None)
    other = next((n for n in ("fire", "dynfire") if n in names), None)
    if not script or not other:
        pytest.skip("the lamp needs a script effect and a built-in one")
    limit = 15
    for i in range(3):
        # at the start of the run
        lamp.post("/api/stop")
        time.sleep(0.4)
        assert scenes.put("tl-lag", {"script": script, "cues": [{"at": 30, "script": script}]}).status_code == 200
        _activate(lamp, "tl-lag")
        time.sleep(1.2)
        lag = _effect_lag(lamp)
        assert lag is not None and abs(lag) <= limit, (i, "at the start", lag)
        # at a cue that cuts to it from another effect
        lamp.post("/api/stop")
        time.sleep(0.4)
        doc = {"script": other, "cues": [{"at": 1.5, "script": script}, {"at": 30, "script": script}]}
        assert scenes.put("tl-lag", doc).status_code == 200
        _activate(lamp, "tl-lag")
        time.sleep(2.8)
        assert _state(lamp)["current"] == script
        lag = _effect_lag(lamp)
        assert lag is not None and abs(lag) <= limit, (i, "at a cue", lag)
        # the scene names the effect that is already running: its clock is set
        lamp.post("/api/stop")
        time.sleep(0.4)
        assert lamp.post("/api/play", json={"file": other}).status_code == 200
        time.sleep(0.8)
        assert scenes.put("tl-lag", {"script": other, "cues": [{"at": 30, "script": other}]}).status_code == 200
        _activate(lamp, "tl-lag")
        time.sleep(1.2)
        lag = _effect_lag(lamp)
        assert lag is not None and abs(lag) <= limit, (i, "already running", lag)
    lamp.post("/api/stop")
    assert _effect_lag(lamp) is None


def test_no_writes_during_a_run(lamp, scenes, effects, on):
    a, b = effects
    doc = {"script": a, "brightness": 40, "loop": 6,
           "cues": [{"at": 1, "fade": 2, "brightness": 200}, {"at": 3.5, "script": b}]}
    assert scenes.put("tl-writes", doc).status_code == 200
    _activate(lamp, "tl-writes")
    time.sleep(1)
    first = _writes(lamp)
    time.sleep(20)
    second = _writes(lamp)
    assert _state(lamp)["timeline"] is not None
    assert second == first, (first, second)


def test_cues_stay_on_time_across_effect_switches(lamp, scenes, kept):
    names = [n for n in lamp.get("/api/js").json()["scripts"] if n != "noop"]
    if len(names) < 4:
        pytest.skip("the lamp needs four effects")
    four, before = names[:4], (names[4:] or [None])[0]
    assert lamp.post("/api/power", json={"on": True}).status_code == 200
    if before:
        assert lamp.post("/api/play", json={"file": before}).status_code == 200
    doc = {"brightness": 100, "cues": [{"at": i + 1, "script": e} for i, e in enumerate(four)]
           + [{"at": 5, "brightness": 160}]}
    assert scenes.put("tl-ontime", doc).status_code == 200
    s = requests.Session()   # one connection: polling must not eat the lamp's heap
    s.headers["Authorization"] = f"Bearer {lamp.admin_token}"
    t0 = time.time()
    r = s.post(f"{lamp.base}/api/scenes/tl-ontime/activate", timeout=TIMEOUT)
    assert r.status_code == 200, r.text
    trace, ended = [], None   # (seconds since activation, current)
    while time.time() - t0 < 7:
        t = time.time()
        st = s.get(f"{lamp.base}/api/state", timeout=TIMEOUT).json()
        trace.append(((t + time.time()) / 2 - t0, st["current"]))
        if st["timeline"] is None:
            ended = trace[-1][0]
            break
        time.sleep(max(0.0, 0.1 - (time.time() - t)))
    s.close()
    seen, late = {}, {}
    for i, e in enumerate(four):
        cue = i + 1
        hit = next((k for k, (at, cur) in enumerate(trace) if cur == e and at >= cue - 0.15), None)
        if hit is None:
            continue
        seen[e] = round(trace[hit][0] - cue, 2)
        # Late by at least the last poll after the cue that still showed something
        # else: a slow poll (Wi-Fi) must not count as a late lamp.
        late[e] = round(max([at - cue for at, _ in trace[:hit] if at >= cue] or [0.0]), 2)
    gap = round(max((b[0] - a[0] for a, b in zip(trace, trace[1:])), default=0), 2)
    print("first seen", seen, "late at least", late, "longest poll gap", gap, "ended", ended)
    assert all(e in seen for e in four), f"effects not seen: {seen}"
    assert all(v <= 1.0 for v in late.values()), (seen, late, gap)
    assert ended is not None and ended <= 6.5, ended


# ---------- start time, power request, limits -------------------------------


def _clock(lamp):
    """True when the lamp has the time (needs NTP_SERVER set for the run)."""
    return bool(os.environ.get("NTP_SERVER")) and bool(lamp.get("/api/ntp").json().get("synced"))


def _need_clock(lamp):
    if not _clock(lamp):
        pytest.skip("the lamp has no time (set NTP_SERVER)")


def _lamp_now(lamp):
    """(lamp clock in ms, this computer's time) at the same moment, taken at
    the end of the round trip with half of it added to the lamp's answer."""
    t0 = time.time()
    now = lamp.get("/api/ntp").json()["now"]
    t1 = time.time()
    return now + (t1 - t0) / 2 * 1000, t1


def _start(lamp, name, body=None, token=None):
    r = lamp.post(f"/api/scenes/{name}/activate", token=token, json=body)
    assert r.status_code == 200, r.text
    return r.json()


def _timed_watch(lamp, until, every=0.15):
    """[(this computer's time mid request, state)] until time.time() >= until."""
    out = []
    while time.time() < until:
        t0 = time.time()
        s = _state(lamp)
        out.append(((t0 + time.time()) / 2, s))
        time.sleep(every)
    return out


def test_activate_answer_fields(lamp, scenes, effects, kept):
    a, _ = effects
    assert scenes.put("tl-ans-plain", {"brightness": 90}).status_code == 200
    assert scenes.put("tl-ans-timed", {"script": a, "loop": 6, "cues": [{"at": 3, "brightness": 80}]}).status_code == 200
    assert scenes.put("tl-ans-power", {"script": a, "loop": 6, "cues": [{"at": 3, "on": True}]}).status_code == 200
    clock = bool(lamp.get("/api/ntp").json().get("synced"))
    assert _start(lamp, "tl-ans-plain") == {"status": "ok", "scene": "tl-ans-plain", "timed": False,
                                            "clock": clock, "power": "kept"}
    assert _start(lamp, "tl-ans-timed") == {"status": "ok", "scene": "tl-ans-timed", "timed": True,
                                            "clock": clock, "power": "kept"}
    for name, timed in (("tl-ans-timed", True), ("tl-ans-plain", False)):
        assert lamp.post("/api/power", json={"on": False}).status_code == 200
        got = _start(lamp, name, {"on": True})
        assert got["power"] == "on" and got["timed"] is timed, got
        assert _state(lamp)["on"] is True, name
    got = _start(lamp, "tl-ans-power", {"on": True})
    assert got["power"] == "scene" and got["timed"] is True, got


def _raw_activate(lamp, name, text):
    return requests.post(f"{lamp.base}/api/scenes/{name}/activate", data=text.encode(),
                         headers={"Authorization": f"Bearer {lamp.admin_token}",
                                  "Content-Type": "application/json"},
                         timeout=TIMEOUT)


def test_activate_body_errors(lamp, scenes, kept):
    assert lamp.post("/api/brightness", json={"brightness": 40}).status_code == 200
    assert scenes.put("tl-body", {"brightness": 91}).status_code == 200
    bad = [("[1]", "body must be a JSON object"),
           ("{", "body must be a JSON object"),
           ('{"startAt": "soon"}', "startAt must be a time in milliseconds"),
           ('{"startAt": -5}', "startAt must be a time in milliseconds"),
           ('{"on": "yes"}', "on must be true or false")]
    if _clock(lamp):
        bad.append(('{"startAt": %d}' % (_lamp_now(lamp)[0] + 120000), "startAt is more than a minute ahead"))
    for text, message in bad:
        r = _raw_activate(lamp, "tl-body", text)
        assert _is_error(r, message), (text, r.status_code, r.text)
    s = _state(lamp)
    assert s["brightness"] == 40 and s["timeline"] is None, "a refused activation applies nothing"


def test_start_at_ahead_waits(lamp, scenes, kept):
    _need_clock(lamp)
    assert lamp.post("/api/brightness", json={"brightness": 40}).status_code == 200
    assert scenes.put("tl-ahead", {"brightness": 150, "cues": [{"at": 5, "brightness": 151}]}).status_code == 200
    now, t_ref = _lamp_now(lamp)
    got = _start(lamp, "tl-ahead", {"startAt": int(now) + 3000})
    assert got["timed"] is True and got["clock"] is True, got
    start = t_ref + 3.0   # the start on this computer's clock
    states = _timed_watch(lamp, start + 1.5)
    early = [s for t, s in states if t < start - 0.3]
    assert early and all(s["timeline"] and s["timeline"]["waiting"] and s["timeline"]["pos"] == 0
                         and s["brightness"] == 40 for s in early), early
    begun = [(t, s) for t, s in states if s["timeline"] and not s["timeline"]["waiting"]]
    assert begun, "the run never started"
    t, s = begun[0]
    assert t > start - 0.3, f"started {start - t:.2f} s early"
    assert s["timeline"]["pos"] <= t - start + 0.4 and s["brightness"] == 150, s


def test_state_says_begun_only_with_the_start_look(lamp, scenes, kept):
    """/api/state read without a pause round the start: "waiting" turns false
    only once the start look is up. It used to follow the clock alone and said
    "begun" for the few milliseconds before the player had stepped (about one
    start in eight was caught with the old look).

    The watch lasts until the lamp says "begun", not a fixed 200 ms: on a busy
    2.4 GHz network an answer now and then takes a few hundred ms to arrive
    (seen on an ESP32-C5 and on a tower lamp), and the run then looked as if
    it had never started. Whether the lamp began on time is judged from the
    position it reports itself, which a slow answer does not change."""
    _need_clock(lamp)
    assert scenes.put("tl-gap", {"brightness": 150, "cues": [{"at": 5, "brightness": 151}]}).status_code == 200
    for i in range(20):
        assert lamp.post("/api/brightness", json={"brightness": 40}).status_code == 200
        t0 = time.time()
        now, t_ref = _lamp_now(lamp)
        off = (t_ref - t0) / 2   # `start` below is right to within half that round trip
        got = _start(lamp, "tl-gap", {"startAt": int(now) + 700})
        assert got["timed"] is True and got["clock"] is True, got
        start = t_ref + 0.7
        time.sleep(max(0, start - 0.12 - time.time()))
        begun = None   # (when the request went out, the position in its answer)
        while time.time() < start + 3.0 and (begun is None or time.time() < start + 0.2):
            sent = time.time()
            s = _state(lamp)
            tl = s["timeline"]
            assert tl, (i, s)
            if tl["waiting"]:
                assert s["brightness"] == 40 and begun is None, (i, "waiting with the start look", s)
            else:
                assert s["brightness"] == 150, (i, "begun with the old look", s)
                if begun is None:
                    begun = (sent, tl["pos"])
        assert begun, (i, "the run never started")
        # The lamp read that position after the request went out, so its run
        # began no earlier than `sent - pos` on this computer's clock.
        sent, pos = begun
        late = sent - pos - start
        assert late <= 0.2 + off, (i, f"the lamp began {late:.2f} s late", begun)
        assert lamp.post("/api/stop").status_code == 200


def test_manual_change_while_waiting_cancels(lamp, scenes, kept):
    _need_clock(lamp)
    assert lamp.post("/api/brightness", json={"brightness": 40}).status_code == 200
    assert scenes.put("tl-cancel", {"brightness": 150, "cues": [{"at": 5, "brightness": 151}]}).status_code == 200
    now, t_ref = _lamp_now(lamp)
    _start(lamp, "tl-cancel", {"startAt": int(now) + 3000})
    assert _state(lamp)["timeline"]["waiting"] is True
    assert lamp.post("/api/brightness", json={"brightness": 77}).status_code == 200
    s = _state(lamp)
    assert s["timeline"] is None and s["scene"] is None, s
    time.sleep(max(0.0, t_ref + 4.0 - time.time()))   # past the start it would have had
    s = _state(lamp)
    assert s["timeline"] is None and s["brightness"] == 77, s


def test_start_at_behind_enters_late(lamp, scenes, kept):
    _need_clock(lamp)
    assert lamp.post("/api/brightness", json={"brightness": 230}).status_code == 200
    # 8 s: brightness glides from 0 to 200 (a cue cannot sit at 0)
    doc = {"brightness": 0, "cues": [{"at": 0.1, "fade": 7.9, "brightness": 200}]}
    assert scenes.put("tl-late", doc).status_code == 200
    now, _ = _lamp_now(lamp)
    _start(lamp, "tl-late", {"startAt": int(now) - 4000})
    first = _state(lamp)
    assert 3.6 <= first["timeline"]["pos"] <= 4.8, first
    assert 75 <= first["brightness"] <= 125, first
    states = [first] + [s for _, s in _timed_watch(lamp, time.time() + 2)]
    assert all(s["brightness"] != 0 for s in states), [s["brightness"] for s in states]


def test_start_at_past_the_end_shows_final_look(lamp, scenes, effects, kept):
    _need_clock(lamp)
    a, b = effects
    assert lamp.post("/api/power", json={"on": True}).status_code == 200
    doc = {"script": a, "brightness": 60, "cues": [{"at": 2, "script": b, "brightness": 140}]}
    assert scenes.put("tl-past", doc).status_code == 200
    now, _ = _lamp_now(lamp)
    _start(lamp, "tl-past", {"startAt": int(now) - 60000})
    s = _state(lamp)
    assert s["timeline"] is None and s["scene"] == "tl-past", s
    assert s["brightness"] == 140 and s["current"] == b, s
    assert lamp.get("/api/play/current").json()["current"] == b, "the final look is saved"


def test_start_at_too_far_ahead_is_400(lamp, scenes, effects, kept):
    _need_clock(lamp)
    a, _ = effects
    assert scenes.put("tl-far-plain", {"brightness": 91}).status_code == 200
    assert scenes.put("tl-far-timed", {"script": a, "cues": [{"at": 2, "brightness": 92}]}).status_code == 200
    for name in ("tl-far-plain", "tl-far-timed"):
        now, _ = _lamp_now(lamp)
        r = lamp.post(f"/api/scenes/{name}/activate", json={"startAt": int(now) + 65000})
        assert _is_error(r, "startAt is more than a minute ahead"), (r.status_code, r.text)
    assert _state(lamp)["timeline"] is None


def test_plain_scene_accepts_start_at(lamp, scenes, kept):
    assert lamp.post("/api/brightness", json={"brightness": 40}).status_code == 200
    assert scenes.put("tl-plain-at", {"brightness": 90}).status_code == 200
    if not _clock(lamp):   # no time: startAt is ignored, the scene applies at once
        got = _start(lamp, "tl-plain-at", {"startAt": 1})
        assert got["clock"] is False and _state(lamp)["brightness"] == 90, got
        return
    now, t_ref = _lamp_now(lamp)
    got = _start(lamp, "tl-plain-at", {"startAt": int(now) + 2000})
    assert got == {"status": "ok", "scene": "tl-plain-at", "timed": False, "clock": True, "power": "kept"}, got
    s = _state(lamp)
    assert s["brightness"] == 40 and s["timeline"]["waiting"] is True, s
    time.sleep(max(0.0, t_ref + 2.8 - time.time()))
    s = _state(lamp)
    assert s["brightness"] == 90 and s["timeline"] is None and s["scene"] == "tl-plain-at", s


@contextlib.contextmanager
def _ai_key(lamp, perms, **extra):
    r = lamp.post("/api/keys", json={"role": "ai", "label": "timed-test", "perms": perms, **extra})
    assert r.status_code == 200, r.text
    e = r.json()
    try:
        yield e["key"]
    finally:
        lamp.delete(f"/api/keys/{e['id']}")


def test_brightness_cap_holds_for_the_run(lamp, scenes, kept):
    doc = {"brightness": 30, "cues": [{"at": 1, "brightness": 200}, {"at": 2.5, "brightness": 220}]}
    assert scenes.put("tl-cap", doc).status_code == 200
    with _ai_key(lamp, ["control"], maxBrightness=60) as tok:
        _start(lamp, "tl-cap", token=tok)
    time.sleep(1.6)
    s = _state(lamp)
    assert s["timeline"] is not None and s["brightness"] == 60, s
    time.sleep(1.5)
    s = _state(lamp)
    assert s["timeline"] is None and s["brightness"] == 60, s


# ---------- reboot (these restart the lamp; keep them last) -----------------


def _reboot(lamp):
    """Restarts the lamp (POST /api/name with its own name) and waits for it."""
    while lamp.get("/api/health").json()["uptime"] < 15:   # boot_guard: never two quick reboots
        time.sleep(1)
    r = lamp.post("/api/name", json={"name": lamp.get("/api").json()["nodeName"]})
    assert r.status_code == 200, r.text
    time.sleep(4)
    end = time.time() + 60
    while time.time() < end:
        try:
            h = lamp.get("/api/health").json()
            if h["uptime"] < 60:
                return h
        except (requests.RequestException, ValueError):
            pass
        time.sleep(1)
    raise AssertionError("the lamp did not come back")


def _until(lamp, ok, seconds):
    """The first state for which ok(state) holds, polled for `seconds`; else the last."""
    end, s = time.time() + seconds, None
    while time.time() < end:
        s = _state(lamp)
        if ok(s):
            break
        time.sleep(0.3)
    return s


def test_reboot_resumes_a_loop_with_its_cap(lamp, scenes, effects, kept):
    a, _ = effects
    doc = {"script": a, "brightness": 50, "loop": 10, "cues": [{"at": 5, "brightness": 200}]}
    assert scenes.put("tl-reboot-loop", doc).status_code == 200
    with _ai_key(lamp, ["control"], maxBrightness=60) as tok:
        _start(lamp, "tl-reboot-loop", token=tok)
    _reboot(lamp)
    s = _until(lamp, lambda s: s["timeline"] is not None, 10)
    assert s["timeline"] is not None and s["timeline"]["loop"] is True, s
    assert s["scene"] == "tl-reboot-loop", s
    if os.environ.get("NTP_SERVER"):   # the clock arrives after the boot: the loop moves to it
        end = time.time() + 40
        while not lamp.get("/api/ntp").json().get("synced") and time.time() < end:
            time.sleep(1)
        assert lamp.get("/api/ntp").json().get("synced"), "the lamp found no time after the reboot"
        time.sleep(1.5)   # the player looks for the clock once a second
        t0 = time.time()
        s = _state(lamp)
        t1 = time.time()
        now = lamp.get("/api/ntp").json()["now"]
        t2 = time.time()
        at_state = now / 1000.0 - ((t1 + t2) / 2 - (t0 + t1) / 2)
        diff = (s["timeline"]["pos"] - at_state % 10 + 5) % 10 - 5
        assert abs(diff) <= 0.3, ("not at the clock position", s["timeline"], now)
    while lamp.get("/api/health").json()["uptime"] < 25:   # boot_guard writes once, 10 s after boot is done
        time.sleep(1)
    first = _writes(lamp)
    states = [s for _, s in _timed_watch(lamp, time.time() + 10.5, every=0.5)]
    assert all(s["timeline"] is not None for s in states)
    assert all(s["brightness"] <= 60 for s in states), [s["brightness"] for s in states]
    assert any(s["brightness"] == 60 for s in states), "the 200 cue lands at the cap"
    assert _writes(lamp) == first, "a resumed loop writes nothing"


def test_reboot_ends_a_run_once_with_its_final_look(lamp, scenes, effects, kept):
    a, b = effects
    assert lamp.post("/api/power", json={"on": True}).status_code == 200
    doc = {"script": a, "brightness": 50, "cues": [{"at": 30, "script": b, "brightness": 140}]}
    assert scenes.put("tl-reboot-once", doc).status_code == 200
    _start(lamp, "tl-reboot-once")
    assert _state(lamp)["timeline"] is not None
    _reboot(lamp)
    s = _until(lamp, lambda s: s["brightness"] == 140, 10)
    assert s["timeline"] is None and s["scene"] == "tl-reboot-once", s
    assert s["brightness"] == 140 and s["current"] == b, s
    assert lamp.get("/api/play/current").json()["current"] == b, "the final look is saved"
    _reboot(lamp)   # and the record is gone: nothing starts again
    s = _until(lamp, lambda s: s["brightness"] == 140 and s["current"] == b, 10)
    assert s["timeline"] is None and s["brightness"] == 140 and s["current"] == b, s


def test_reboot_while_waiting_starts_nothing(lamp, scenes, kept):
    end = time.time() + 40   # the previous test rebooted the lamp: its clock may still be on the way
    while os.environ.get("NTP_SERVER") and not _clock(lamp) and time.time() < end:
        time.sleep(1)
    _need_clock(lamp)
    assert lamp.post("/api/brightness", json={"brightness": 80}).status_code == 200
    assert scenes.put("tl-reboot-wait", {"cues": [{"at": 2, "brightness": 200}]}).status_code == 200
    while lamp.get("/api/health").json()["uptime"] < 15:   # so _reboot restarts at once, well before the start
        time.sleep(1)
    now, _ = _lamp_now(lamp)
    _start(lamp, "tl-reboot-wait", {"startAt": int(now) + 20000})
    assert _state(lamp)["timeline"]["waiting"] is True
    _reboot(lamp)
    end = time.time() + 30
    while time.time() < end:
        s = _state(lamp)
        assert s["timeline"] is None and s["brightness"] == 80, s
        time.sleep(1)
    first = _writes(lamp)
    time.sleep(10)
    assert _writes(lamp) == first, "nothing is written after such a boot"
