"""Timed scenes: a scene document may carry cues, a loop and a fade.

Pins what the lamp stores, which documents it refuses (exact messages), that a
save without cue keys keeps the stored timeline, and that 4 KB documents save,
list and are refused one byte over. Nothing here plays a scene.

Every test stores under a `tl-...` name; the fixture deletes them again, also
when a test fails.
"""
import json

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
    return names[0], names[1]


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
