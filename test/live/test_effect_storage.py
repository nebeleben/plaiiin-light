"""What an effect upload leaves on the lamp, also when it fails, and which
effect names the lamp stores.

An effect is two files on the lamp: its source and the code compiled from it.
An upload must leave either the whole new effect or exactly what was there
before.

The two tests of failed writes fill the lamp's storage. They write a few
hundred KB to the flash and take some minutes (a failing write can take over
ten seconds), so they run only with FILL_STORAGE=1.
"""
import os
import time

import pytest
import requests

T = 60                       # a write to a full storage can take over 10 s
KEEP = "zz-test-keep"        # the effect whose stored version is watched
FILL = "zz-test-fill"        # prefix of the effects that only take up space

SINWAVE = os.path.join(os.path.dirname(__file__), "..", "..", "effects", "default", "sinwave.js")


def _source(size, tag):
    """The sine wave effect, padded with a comment to `size` bytes. `tag` makes
    two versions of the same size differ."""
    with open(SINWAVE, "rb") as f:
        src = f.read()
    return src + b"\n//" + tag.encode() * (size - len(src) - 4) + b"\n"


def _auth(lamp):
    return {"Authorization": f"Bearer {lamp.admin_token}"}


def _put(lamp, name, source):
    return requests.put(f"{lamp.base}/api/js/{name}", data=source, timeout=T,
                        headers={**_auth(lamp), "Content-Type": "text/plain"})


def _stored(lamp, name):
    """What the lamp holds under `name`: (status, source, compiled code,
    whether the compiled code loads)."""
    src = requests.get(f"{lamp.base}/api/js/{name}", headers=_auth(lamp), timeout=T)
    bc = requests.get(f"{lamp.base}/api/js/{name}.bc", headers=_auth(lamp), timeout=T)
    tunes = requests.get(f"{lamp.base}/api/js/{name}/params", headers=_auth(lamp), timeout=T)
    return (src.status_code, src.content if src.status_code == 200 else None,
            bc.content if bc.status_code == 200 else None, tunes.status_code == 200)


def _names(lamp):
    scripts = requests.get(f"{lamp.base}/api/js", headers=_auth(lamp), timeout=T).json()["scripts"]
    return [s["name"] if isinstance(s, dict) else s for s in scripts]


def _storage(lamp):
    return requests.get(f"{lamp.base}/api/storage", headers=_auth(lamp), timeout=T).json()


def _free(lamp):
    return _storage(lamp)["free"]


def _used(lamp):
    return _storage(lamp)["used"]


def _delete(lamp, name):
    requests.delete(f"{lamp.base}/api/js/{name}", headers=_auth(lamp), timeout=T)


@pytest.fixture
def clean(lamp):
    """Removes every effect these tests made, before and after."""
    def sweep():
        for name in _names(lamp):
            if name.startswith("zz-test-"):
                _delete(lamp, name)
    sweep()
    yield
    sweep()


def test_an_update_replaces_the_whole_effect(lamp, clean):
    used = _used(lamp)
    first, second = _source(6000, "a"), _source(9000, "b")
    assert _put(lamp, KEEP, first).status_code == 200
    status, source, code1, loads = _stored(lamp, KEEP)
    assert (status, source, loads) == (200, first, True)
    assert _put(lamp, KEEP, second).status_code == 200
    status, source, code2, loads = _stored(lamp, KEEP)
    assert (status, source, loads) == (200, second, True)
    assert code2 is not None
    assert _names(lamp).count(KEEP) == 1
    # nothing but the effect is left: no working file of the write
    assert not [n for n in _names(lamp) if "tmp" in n or "~" in n]
    _delete(lamp, KEEP)
    assert _stored(lamp, KEEP)[0] == 404
    assert _used(lamp) == used, "the space of the effect came back"


@pytest.mark.parametrize("length", [27, 28, 29, 31, 32])
def test_an_effect_name_may_be_32_characters(lamp, clean, length):
    """A file name on the lamp has room for a 27-character effect name; longer
    names are stored under packed file names. Both sides of that step, and the
    longest name."""
    name = ("zz-test-Az09_-.cdefghijklmnopqrstuvwxyz")[:length - 1] + "Z"
    assert len(name) == length
    first, second = _source(3000, "a"), _source(4000, "b")
    r = _put(lamp, name, first)
    assert r.status_code == 200, r.text
    status, source, code, loads = _stored(lamp, name)
    assert (status, source, loads) == (200, first, True) and code
    assert _names(lamp).count(name) == 1
    # an update goes to the same effect, not to a second one
    assert _put(lamp, name, second).status_code == 200
    status, source, code, loads = _stored(lamp, name)
    assert (status, source, loads) == (200, second, True) and code
    assert _names(lamp).count(name) == 1
    # a tune change rewrites the compiled code under the same name
    r = requests.put(f"{lamp.base}/api/js/{name}/params", json={"wavelength": 17},
                     headers=_auth(lamp), timeout=T)
    assert r.status_code == 200, r.text
    tunes = requests.get(f"{lamp.base}/api/js/{name}/params", headers=_auth(lamp), timeout=T).json()
    assert {t["name"]: t["value"] for t in tunes["items"]}["wavelength"] == 17
    r = requests.delete(f"{lamp.base}/api/js/{name}", headers=_auth(lamp), timeout=T)
    assert r.status_code == 200, r.text
    assert _stored(lamp, name)[:3] == (404, None, None), "source and compiled code are gone"
    assert name not in _names(lamp)


def test_long_effect_names_that_differ_at_the_end_are_two_effects(lamp, clean):
    a, b = "zz-test-" + "n" * 23 + "a", "zz-test-" + "n" * 23 + "b"
    shorter = a[:-1]
    sources = {a: _source(3000, "a"), b: _source(3000, "b"), shorter: _source(3000, "c")}
    for name, src in sources.items():
        assert _put(lamp, name, src).status_code == 200, name
    for name, src in sources.items():
        assert _stored(lamp, name)[1] == src, name
    _delete(lamp, a)
    assert _stored(lamp, a)[0] == 404
    assert _stored(lamp, b)[1] == sources[b] and _stored(lamp, shorter)[1] == sources[shorter]


@pytest.mark.parametrize("name", ["z" * 33, "z" * 48, "z" * 80, ".zz-test-hidden"])
def test_a_bad_effect_name_is_refused(lamp, clean, name):
    used = _used(lamp)
    r = _put(lamp, name, _source(3000, "a"))
    assert r.status_code == 400
    assert r.json()["message"] == "bad effect name (1-32 of A-Z a-z 0-9 _ - .)"
    assert name not in _names(lamp)
    assert _used(lamp) == used


def test_a_tune_change_is_stored_with_the_effect(lamp, clean):
    assert _put(lamp, KEEP, _source(6000, "a")).status_code == 200
    before = _stored(lamp, KEEP)
    r = requests.put(f"{lamp.base}/api/js/{KEEP}/params", json={"wavelength": 17},
                     headers=_auth(lamp), timeout=T)
    assert r.status_code == 200, r.text
    after = _stored(lamp, KEEP)
    assert after[1] == before[1], "the source is untouched"
    assert after[3], "the compiled code still loads"
    tunes = requests.get(f"{lamp.base}/api/js/{KEEP}/params", headers=_auth(lamp), timeout=T).json()
    values = {t["name"]: t["value"] for t in tunes["items"]}
    assert values["wavelength"] == 17


def test_a_failed_upload_changes_nothing(lamp, clean):
    """Fills the storage, then keeps uploading at each fill level on the way to
    full. Whenever the lamp refuses an upload, what it holds must be what it
    held before: the same effect under an existing name, nothing under a new
    one."""
    if os.environ.get("FILL_STORAGE") != "1":
        pytest.skip("set FILL_STORAGE=1 to run (fills the lamp's storage, takes minutes)")
    used_at_start = _used(lamp)
    wrong = []
    failed = {"new": 0, "update": 0}
    count = [0]

    def filler(size):
        name = f"{FILL}{count[0]}"
        count[0] += 1
        r = _put(lamp, name, _source(size, "x"))
        if r.status_code == 200:
            return name
        failed["new"] += 1
        held = _stored(lamp, name)
        if held[0] != 404 or name in _names(lamp):
            wrong.append(f"new {size} B effect refused ({r.text}, {_free(lamp)} B free), "
                         f"but the lamp holds {len(held[1] or b'')} bytes under its name")
        return None

    held = _source(8000, "a")
    assert _put(lamp, KEEP, held).status_code == 200
    held = _stored(lamp, KEEP)
    assert held[3]

    last = None
    while True:
        name = filler(40000)
        if not name:
            break
        last = name
    assert last, "not even one 40 KB effect fits"
    _delete(lamp, last)                 # step back from full, then walk towards it

    quiet = 0
    for step in range(16):
        for i, size in enumerate((30000, 12000, 3000)):
            r = _put(lamp, KEEP, _source(size, "bcdefghijklmnopqrstuvwxyz"[(step * 3 + i) % 25]))
            now = _stored(lamp, KEEP)
            if r.status_code == 200:
                if not now[3]:
                    wrong.append(f"update to {size} B accepted, but its compiled code doesn't load")
                held = now
                continue
            failed["update"] += 1
            if now != held:
                wrong.append(f"update to {size} B refused ({r.text}, {_free(lamp)} B free), but the "
                             f"stored effect changed: source {len(now[1] or b'')} bytes "
                             f"(was {len(held[1])}), compiled code "
                             f"{'the same' if now[2] == held[2] else 'different'}, loads: {now[3]}")
                _delete(lamp, KEEP)     # go on from a known version
                assert _put(lamp, KEEP, _source(3000, "a")).status_code == 200
                held = _stored(lamp, KEEP)
        quiet = 0 if filler(6000) else quiet + 1
        if quiet >= 2:
            break

    assert failed["new"] >= 1 and failed["update"] >= 1, f"the storage never got full: {failed}"
    assert not wrong, "\n".join(wrong)
    for name in _names(lamp):
        if name.startswith("zz-test-"):
            _delete(lamp, name)
    assert _used(lamp) == used_at_start, "all the space came back"


def _tunes(lamp, name):
    r = requests.get(f"{lamp.base}/api/js/{name}/params", headers=_auth(lamp), timeout=T)
    return {t["name"]: t["value"] for t in r.json()["items"]}


def _tune(lamp, name, **values):
    return requests.put(f"{lamp.base}/api/js/{name}/params", json=values, headers=_auth(lamp), timeout=T)


def test_a_full_storage_refuses_at_once_and_still_takes_tunes(lamp, clean):
    """An upload without room was refused only after the file system had cleaned
    up all of the storage: up to 13 s in which the lamp answered nobody. It is
    refused before anything is written now, and early enough that a tune
    change, which needs room for a second copy of the compiled code, works."""
    if os.environ.get("FILL_STORAGE") != "1":
        pytest.skip("set FILL_STORAGE=1 to run (fills the lamp's storage, takes minutes)")
    assert _put(lamp, KEEP, _source(3000, "a")).status_code == 200
    slow, refused, count = [], 0, 0

    def timed(what, r):
        # an accepted 40 KB upload takes 2 s by itself
        if r.elapsed.total_seconds() > (4 if r.status_code == 200 else 1.5):
            slow.append((what, r.status_code, r.elapsed.total_seconds(), _free(lamp)))
        return r

    for size in (40000, 12000, 3000, 900):
        while True:
            r = timed(f"upload {size}", _put(lamp, f"{FILL}{count}", _source(size, "x")))
            count += 1
            if r.status_code != 200:
                break
        assert r.status_code == 507 and r.json()["message"].startswith("storage full"), r.text
        assert f"{FILL}{count - 1}" not in _names(lamp)
        refused += 1
        for value in range(20 + size % 7, 50, 3):
            r = timed("tune change", _tune(lamp, KEEP, wavelength=value))
            assert r.status_code == 200, r.text
            assert _tunes(lamp, KEEP)["wavelength"] == value
    assert refused == 4
    assert not slow, slow
    held = _stored(lamp, KEEP)
    r = timed("larger update", _put(lamp, KEEP, _source(20000, "b")))
    assert r.status_code == 507 and _stored(lamp, KEEP) == held
    assert _put(lamp, KEEP, _source(3000, "c")).status_code == 200, "an update that is not larger still goes in"
    for name in _names(lamp):
        if name.startswith(FILL):
            _delete(lamp, name)
    assert _put(lamp, KEEP, _source(20000, "b")).status_code == 200, "works again with room"


def test_the_tunes_of_a_hardcoded_effect_survive_its_start(lamp):
    """Their saved form was read back wrong: every value became its minimum."""
    before = {k: lamp.get(p).json() for k, p in (("play", "/api/play/current"), ("state", "/api/state"))}
    tunes = {n: _tunes(lamp, n) for n in ("carousel", "fire")}
    other = next(n for n in _names(lamp) if n not in tunes)
    try:
        lamp.post("/api/power", json={"on": True})
        for name, values in (("carousel", {"dwell": 12, "fade": 2}), ("fire", {"speed": 6, "cooling": 2})):
            assert _tune(lamp, name, **values).status_code == 200
            for play in (name, other, name):
                assert lamp.post("/api/play", json={"file": play}).status_code == 200
                time.sleep(0.5)
            now = _tunes(lamp, name)
            assert {k: now[k] for k in values} == values
    finally:
        for name, values in tunes.items():
            _tune(lamp, name, **values)
        lamp.post("/api/play", json={"file": before["play"]["current"]})
        lamp.post("/api/mode", json={"mode": before["state"]["mode"]})
        lamp.post("/api/power", json={"on": before["state"]["on"]})
