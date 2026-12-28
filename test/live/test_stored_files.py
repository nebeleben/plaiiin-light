"""What a write of a scene, the drawn frame, an image or an image label leaves
on the lamp, also when it fails, and which scene names the lamp stores.

Each of them is one file on the lamp. A write must leave either the whole new
file or exactly what was there before.

The last test fills the lamp's storage until writes fail. It writes a few
hundred KB to the flash and takes many minutes (a failing write can take over
ten seconds), so it runs only with FILL_STORAGE=1.

The tests store scenes and effects under `zz-test-...` names and remove them
again, with the images they saved. The drawn frame is put back at the end; if
the lamp had none, the frame of the test stays (there is no call to remove it).
"""
import json
import os

import pytest
import requests

T = 60                       # a write to a full storage can take over 10 s
KEEP = "zz-test-keep"        # the scene whose stored version is watched
FILL = "zz-test-f"           # prefix of the scenes and effects that only take up space

SINWAVE = os.path.join(os.path.dirname(__file__), "..", "..", "effects", "default", "sinwave.js")


def _auth(lamp):
    return {"Authorization": f"Bearer {lamp.admin_token}"}


def _get(lamp, path):
    return requests.get(lamp.base + path, headers=_auth(lamp), timeout=T)


def _scene(n, large):
    """A timed scene of about 3.7 KB, or a plain one of about 100 bytes. `n`
    makes two versions differ."""
    doc = {"mode": "js", "script": "s" * 40, "color": [n % 256, 2, 3], "brightness": 100}
    if large:
        doc["loop"] = 600
        doc["cues"] = [{"at": 10 * (i + 1), "fade": 1, "script": "c" * 40,
                        "params": {("t%02d" % k) + "x" * 20: (n + i + k) % 200 for k in range(5)}}
                       for i in range(16)]
    return doc


def _put_scene(lamp, name, doc):
    # A save without timeline keys keeps the stored timeline; empty cues drop it.
    send = doc if "cues" in doc else {**doc, "cues": []}
    return requests.put(f"{lamp.base}/api/scenes/{name}", json=send, headers=_auth(lamp), timeout=T)


def _scene_held(lamp, name=KEEP):
    """(status, the stored scene as the lamp returns it)."""
    r = _get(lamp, f"/api/scenes/{name}")
    return (r.status_code, r.content if r.status_code == 200 else None)


def _is(held, doc):
    try:
        return held[0] == 200 and json.loads(held[1]) == doc
    except ValueError:
        return False


def _grid(lamp):
    info = requests.get(lamp.base + "/api", timeout=T).json()
    return info["logicalW"], info["logicalH"]


def _frame(lamp, n):
    w, h = _grid(lamp)
    return bytes((n * 7 + i) % 251 for i in range(w * h * 3))


def _post_frame(lamp, data):
    return requests.post(lamp.base + "/api/frame", data=data, timeout=T,
                         headers={**_auth(lamp), "Content-Type": "application/octet-stream"})


def _delete_frame(lamp):
    return requests.delete(lamp.base + "/api/frame", headers=_auth(lamp), timeout=T)


def _frame_held(lamp):
    r = _get(lamp, "/api/frame")
    return (r.status_code, r.content if r.status_code == 200 else None)


def _images(lamp):
    """name -> label of every stored image."""
    return {i["name"]: i.get("label", "") for i in _get(lamp, "/api/images").json()["images"]}


def _save_image(lamp, label):
    return requests.post(lamp.base + "/api/images", json={"label": label}, headers=_auth(lamp), timeout=T)


def _label(lamp, name, label):
    return requests.post(f"{lamp.base}/api/images/{name}/label", json={"label": label},
                         headers=_auth(lamp), timeout=T)


def _storage(lamp):
    return _get(lamp, "/api/storage").json()


def _put_effect(lamp, name, size):
    with open(SINWAVE, "rb") as f:
        src = f.read()
    src += b"\n//" + b"x" * (size - len(src) - 4) + b"\n"
    return requests.put(f"{lamp.base}/api/js/{name}", data=src, timeout=T,
                        headers={**_auth(lamp), "Content-Type": "text/plain"})


@pytest.fixture
def clean(lamp):
    """Removes every scene, effect and image these tests made, before and
    after, and puts the drawn frame back."""
    frame = _frame_held(lamp)
    images = set(_images(lamp))

    def sweep():
        for s in _get(lamp, "/api/scenes").json()["scenes"]:
            if s["name"].startswith("zz-test-"):
                requests.delete(f"{lamp.base}/api/scenes/{s['name']}", headers=_auth(lamp), timeout=T)
        for e in _get(lamp, "/api/js").json()["scripts"]:
            name = e["name"] if isinstance(e, dict) else e
            if name.startswith("zz-test-"):
                requests.delete(f"{lamp.base}/api/js/{name}", headers=_auth(lamp), timeout=T)
        for name in set(_images(lamp)) - images:
            requests.delete(f"{lamp.base}/api/images/{name}", headers=_auth(lamp), timeout=T)
    sweep()
    yield
    sweep()
    if frame[0] == 200:
        _post_frame(lamp, frame[1])
    else:
        _delete_frame(lamp)


def test_a_scene_update_replaces_the_whole_scene(lamp, clean):
    used = _storage(lamp)["used"]
    for n, large in ((1, True), (2, False), (3, True), (4, True)):
        doc = _scene(n, large)
        assert _put_scene(lamp, KEEP, doc).status_code == 200
        assert _is(_scene_held(lamp), doc)
    names = [s["name"] for s in _get(lamp, "/api/scenes").json()["scenes"]]
    assert names.count(KEEP) == 1
    # nothing but the scene is left: no working file of the write
    assert not [n for n in names if "tmp" in n or "~" in n]
    requests.delete(f"{lamp.base}/api/scenes/{KEEP}", headers=_auth(lamp), timeout=T)
    assert _scene_held(lamp)[0] == 404
    assert _storage(lamp)["used"] == used, "the space of the scene came back"


@pytest.mark.parametrize("length", [1, 19, 20, 21, 26, 31, 32])
def test_a_scene_name_may_be_32_characters(lamp, clean, length):
    """A file name on the lamp has room for a 19-character scene name; longer
    names are stored under a packed file name. Both sides of that step, and
    the longest name."""
    name = ("zz-test-" + "Az09_-bcdefghijklmnopqrstuvwxyz")[:length] if length >= 8 else "z" * length
    doc = _scene(length, False)
    try:
        r = _put_scene(lamp, name, doc)
        assert r.status_code == 200, r.text
        assert _is(_scene_held(lamp, name), doc)
        listed = [s for s in _get(lamp, "/api/scenes").json()["scenes"] if s["name"] == name]
        assert len(listed) == 1 and listed[0]["scene"] == doc
        # an update goes to the same scene, not to a second one
        doc = _scene(length + 1, True)
        assert _put_scene(lamp, name, doc).status_code == 200
        assert _is(_scene_held(lamp, name), doc)
        names = [s["name"] for s in _get(lamp, "/api/scenes").json()["scenes"]]
        assert names.count(name) == 1
    finally:
        r = requests.delete(f"{lamp.base}/api/scenes/{name}", headers=_auth(lamp), timeout=T)
    assert r.status_code == 200, r.text
    assert _scene_held(lamp, name)[0] == 404
    assert name not in [s["name"] for s in _get(lamp, "/api/scenes").json()["scenes"]]


def test_long_scene_names_that_differ_at_the_end_are_two_scenes(lamp, clean):
    a, b = "zz-test-" + "n" * 23 + "a", "zz-test-" + "n" * 23 + "b"
    shorter = a[:-1]
    docs = {a: _scene(1, False), b: _scene(2, False), shorter: _scene(3, False)}
    try:
        for name, doc in docs.items():
            assert _put_scene(lamp, name, doc).status_code == 200, name
        for name, doc in docs.items():
            assert _is(_scene_held(lamp, name), doc), name
        assert requests.delete(f"{lamp.base}/api/scenes/{a}", headers=_auth(lamp), timeout=T).status_code == 200
        assert _scene_held(lamp, a)[0] == 404
        assert _is(_scene_held(lamp, b), docs[b]) and _is(_scene_held(lamp, shorter), docs[shorter])
    finally:
        for name in docs:
            requests.delete(f"{lamp.base}/api/scenes/{name}", headers=_auth(lamp), timeout=T)


def test_a_scene_name_of_33_characters_is_refused(lamp, clean):
    r = _put_scene(lamp, "z" * 33, _scene(0, False))
    assert r.status_code == 400
    assert r.json() == {"error": "bad scene name (1-32 of A-Z a-z 0-9 _ -)", "code": 400}


def test_a_frame_an_image_and_its_label_are_stored_whole(lamp, clean):
    for n in (1, 2):
        assert _post_frame(lamp, _frame(lamp, n)).status_code == 200
        assert _frame_held(lamp) == (200, _frame(lamp, n))
    r = _save_image(lamp, "zz-test-first")
    assert r.status_code == 200, r.text
    name = r.json()["name"]
    assert _get(lamp, f"/api/images/{name}").content == _frame(lamp, 2)
    assert _images(lamp)[name] == "zz-test-first"
    assert _label(lamp, name, "zz-test-second").status_code == 200
    assert _images(lamp)[name] == "zz-test-second"
    assert _label(lamp, name, "").status_code == 200
    assert _images(lamp)[name] == ""
    assert _get(lamp, f"/api/images/{name}").content == _frame(lamp, 2), "the label left the image alone"


def test_a_deleted_frame_is_gone_and_its_image_stays(lamp, clean):
    assert _post_frame(lamp, _frame(lamp, 3)).status_code == 200
    r = _save_image(lamp, "zz-test-kept")
    assert r.status_code == 200, r.text
    name = r.json()["name"]
    r = _delete_frame(lamp)
    assert r.status_code == 200 and r.json() == {"status": "ok"}, r.text
    assert _frame_held(lamp) == (404, None)
    assert _get(lamp, f"/api/images/{name}").content == _frame(lamp, 3), "the image is its own copy"
    assert _delete_frame(lamp).status_code == 200      # nothing stored: still fine
    assert _post_frame(lamp, _frame(lamp, 4)).status_code == 200
    assert _frame_held(lamp) == (200, _frame(lamp, 4))


def test_deleting_the_frame_a_lamp_shows_leaves_it_in_frame_mode(lamp, clean):
    """The lamp goes back to its colour and stays in frame mode: the next
    drawing shows at once."""
    before = _get(lamp, "/api/state").json()
    try:
        assert _post_frame(lamp, _frame(lamp, 5)).status_code == 200
        assert lamp.post("/api/mode", json={"mode": "frame"}).status_code == 200
        assert lamp.post("/api/power", json={"on": True}).status_code == 200
        assert _delete_frame(lamp).status_code == 200
        s = _get(lamp, "/api/state").json()
        assert s["mode"] == "frame" and s["on"] is True, s
        assert _frame_held(lamp) == (404, None)
        assert _post_frame(lamp, _frame(lamp, 6)).status_code == 200
        assert _frame_held(lamp) == (200, _frame(lamp, 6))
        h = _get(lamp, "/api/health").json()
        assert h["safeBoot"] is False and h["resetReason"] != "panic", h
    finally:
        lamp.post("/api/mode", json={"mode": before["mode"]})
        lamp.post("/api/power", json={"on": before["on"]})


def test_a_failed_write_changes_nothing(lamp, clean):
    """Fills the storage, gives a few KB back, then takes two more pages at a
    time. At each fill level it updates a scene to a large and back to a small
    version, stores a frame, changes an image's label and saves a new image.
    Whenever the lamp refuses one of them, what it holds must be what it held
    before; whenever it accepts one, it must hold all of it."""
    if os.environ.get("FILL_STORAGE") != "1":
        pytest.skip("set FILL_STORAGE=1 to run (fills the lamp's storage, takes many minutes)")
    wrong = []
    refused = {"scene": 0, "frame": 0, "label": 0, "image": 0}

    assert _put_scene(lamp, KEEP, _scene(0, False)).status_code == 200
    assert _post_frame(lamp, _frame(lamp, 0)).status_code == 200
    r = _save_image(lamp, "zz-test-0")
    assert r.status_code == 200, r.text
    first = r.json()["name"]

    count = 0
    last = None
    # Down to a small size: what is given back below must be less than the
    # walk towards full takes (the lamp keeps a reserve, and a 40 KB effect
    # given back would leave the storage far from full).
    def fill(size):
        nonlocal count, last, last_size
        while _put_effect(lamp, f"{FILL}{count}", size).status_code == 200:
            last, last_size = f"{FILL}{count}", size
            count += 1
        count += 1

    last_size = 0
    for size in (40000, 6000, 1500):
        fill(size)
    assert last, "not even one effect fits"
    # Full right after a large one, the smaller ones found no room beside the
    # reserve: give that one back and fill its room with small ones.
    if last_size > 1500:
        requests.delete(f"{lamp.base}/api/js/{last}", headers=_auth(lamp), timeout=T)
        fill(1500)
    # step back from full, then walk towards it
    requests.delete(f"{lamp.base}/api/js/{last}", headers=_auth(lamp), timeout=T)

    def scene_update(step, large):
        before = _scene_held(lamp)
        doc = _scene(step, large)
        r = _put_scene(lamp, KEEP, doc)
        now = _scene_held(lamp)
        what = "larger" if large else "smaller"
        if r.status_code == 200:
            if not _is(now, doc):
                wrong.append(f"step {step}: {what} scene accepted, but the lamp holds {now[0]} with "
                             f"{len(now[1] or b'')} bytes that are not the scene sent")
        else:
            refused["scene"] += 1
            if now != before:
                wrong.append(f"step {step}: {what} scene refused ({r.text.strip()}), but the stored scene "
                             f"changed: {now[0]}, {len(now[1] or b'')} bytes (was {len(before[1] or b'')})")
        if now[0] != 200:               # go on from a known scene
            _put_scene(lamp, KEEP, _scene(0, False))

    quiet = 0
    for step in range(1, 31):
        scene_update(step, True)
        scene_update(step, False)

        before = _frame_held(lamp)
        r = _post_frame(lamp, _frame(lamp, step))
        now = _frame_held(lamp)
        if r.status_code == 200:
            if now != (200, _frame(lamp, step)):
                wrong.append(f"step {step}: frame accepted, but reading it gives {now[0]}")
        else:
            refused["frame"] += 1
            if now != before:
                wrong.append(f"step {step}: frame refused, but the stored frame changed: "
                             f"{now[0]} (was {before[0]})")

        before = _images(lamp)
        r = _label(lamp, first, f"zz-test-{step}")
        now = _images(lamp)
        if r.status_code == 200:
            if now.get(first) != f"zz-test-{step}":
                wrong.append(f"step {step}: label accepted, but the lamp holds {now.get(first)!r}")
        else:
            refused["label"] += 1
            if now != before:
                wrong.append(f"step {step}: label refused, but it changed: {now.get(first)!r} "
                             f"(was {before.get(first)!r})")

        before = _images(lamp)
        frame = _frame_held(lamp)
        r = _save_image(lamp, f"zz-new-{step}")
        now = _images(lamp)
        if r.status_code == 200:
            name = r.json()["name"]
            got = _get(lamp, f"/api/images/{name}")
            if got.status_code != 200 or got.content != frame[1] or now.get(name) != f"zz-new-{step}":
                wrong.append(f"step {step}: image {name} accepted, but reading it gives {got.status_code} "
                             f"with {len(got.content)} bytes and the label {now.get(name)!r}")
            requests.delete(f"{lamp.base}/api/images/{name}", headers=_auth(lamp), timeout=T)
        else:
            refused["image"] += 1
            if frame[0] == 200 and now != before:
                wrong.append(f"step {step}: image refused ({r.text.strip()}), but the list changed: "
                             f"{sorted(set(now) ^ set(before))}")

        # two pages fuller
        quiet = 0 if _put_scene(lamp, f"{FILL}{step}", _scene(step, False)).status_code == 200 else quiet + 1
        if quiet >= 3:
            break

    assert refused["scene"] >= 1, f"the storage never got full: {refused}"
    assert not wrong, "\n".join(wrong)
