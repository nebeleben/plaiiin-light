"""Scenes, the drawn frame and images stay readable while another task of the
lamp replaces or removes their files.

A stored file is replaced in two steps (the old one is removed, the new one
renamed). Requests are handled one after the other, so a request never meets
another request's file half way; a packet from a swarm member does, it is
handled on a task of its own. So a member activates scenes here while the
first lamp saves the same scene, or reads the frame that the scene's image is
being written to.

Needs two unpaired test lamps, LAMP_HOST and LAMP_HOST2 (skipped otherwise).
The swarm is a throwaway one; the fixtures are those of test_timed_swarm.py
and test_swarm_effects.py. Everything is stored under `zz-test-sw...` names
and removed again, with the images saved; the frame is put back.
"""
import threading
import time

import pytest
import requests

from test_swarm_effects import PREFIX, _applied, _auth, other, stored  # noqa: F401  (fixtures)
from test_timed_swarm import (lamp2, restore, swarm,  # noqa: F401  (fixtures)
                              QUIET, _heard, _rx, _state, _until)

T = 60                       # a write can wait many seconds for a clean-up of the flash
SCENES = (PREFIX + "-f0", PREFIX + "-f1")


def _activate(lamp, name):
    r = lamp.post(f"/api/scenes/{name}/activate")
    assert r.status_code == 200, r.text


def _frame(lamp):
    return requests.get(lamp.base + "/api/frame", headers=_auth(lamp), timeout=T)


def _post_frame(lamp, data):
    r = requests.post(lamp.base + "/api/frame", data=data, timeout=T,
                      headers={**_auth(lamp), "Content-Type": "application/octet-stream"})
    assert r.status_code == 200, r.text


def _images(lamp):
    return {i["name"] for i in lamp.get("/api/images").json()["images"]}


@pytest.fixture
def pictures(lamp):
    """Puts back the first lamp's frame and removes the images a test saved."""
    held, before = _frame(lamp), _images(lamp)
    yield
    for name in _images(lamp) - before:
        lamp.delete(f"/api/images/{name}")
    if held.status_code == 200:
        _post_frame(lamp, held.content)


def test_a_scene_being_saved_is_still_activated_by_a_member(swarm, stored):
    """The first lamp saves the scene over and over while the second activates
    it: the first finds its copy every time."""
    lamp, lamp2 = swarm
    docs = {name: {"color": [10 + 90 * i, 60, 200], "brightness": 70, "note": "x" * 1500}
            for i, name in enumerate(SCENES)}
    for l in swarm:
        for name, doc in docs.items():
            stored.scene(l, name, doc)
    wrong, saves, lost = [], 0, 0
    for i in range(24):
        name = SCENES[i % 2]
        done = threading.Event()
        answers = []

        def save():
            while not done.is_set():
                answers.append(requests.put(f"{lamp.base}/api/scenes/{name}", json=docs[name],
                                            headers=_auth(lamp), timeout=T).status_code)

        saver = threading.Thread(target=save)
        rx0, applied0 = _rx(lamp), _applied(lamp)
        saver.start()
        try:
            time.sleep(0.02 * (i % 10))
            _activate(lamp2, name)
            time.sleep(QUIET)
        finally:
            done.set()
            saver.join()
        saves += len(answers)
        assert set(answers) == {200}, answers
        s = _until([lamp], lambda st: st[0]["scene"] == name, 5)[0]
        # Two packets say it: the scene's name and the state. With only one of
        # them applied the name was lost on the way, which happens to a lamp
        # with poor reception (2 of 80 on the C5 board, with no save going on).
        if s["scene"] != name and _applied(lamp) - applied0 < 2:
            lost += 1
        elif s["scene"] != name:
            wrong.append((i, f"scene {s['scene']}, not {name}; {_heard(lamp, rx0, 2)}"))
    assert saves >= 48, f"only {saves} saves"
    assert not wrong, (f"{len(wrong)} of 24 activations not followed, {saves} saves", wrong)
    assert lost <= 4, f"{lost} of 24 scene packets never arrived: the lamps hear each other too badly"


def test_the_frame_stays_readable_while_a_members_scene_writes_it(swarm, stored, pictures):
    """The first lamp's two scenes show an image each, so every activation on
    the second lamp writes the first lamp's frame. Asked for all the while,
    the frame is there every time, whole, and can be saved as an image."""
    lamp, lamp2 = swarm
    info = requests.get(lamp.base + "/api", timeout=T).json()
    size = info["logicalW"] * info["logicalH"] * 3
    frames = [bytes([40 + 100 * i, 20, 90]) * (size // 3) for i in range(2)]
    for i, name in enumerate(SCENES):
        _post_frame(lamp, frames[i])
        r = lamp.post("/api/images", json={"label": f"zz {i}"})
        assert r.status_code == 200, r.text
        stored.scene(lamp, name, {"image": r.json()["name"], "brightness": 70})
        stored.scene(lamp2, name, {"color": [10 + 90 * i, 60, 200], "brightness": 70})
    applied0 = _applied(lamp)
    done = threading.Event()

    def change():
        i = 0
        while not done.is_set():
            _activate(lamp2, SCENES[i % 2])
            i += 1
            time.sleep(0.3)

    changer = threading.Thread(target=change)
    changer.start()
    wrong, asked = [], 0
    try:
        end = time.time() + 25
        while time.time() < end:
            asked += 1
            r = _frame(lamp)
            if r.status_code != 200 or r.content not in frames:
                wrong.append(("frame", r.status_code, r.text[:60]))
            if asked % 10 == 0:
                r = requests.post(lamp.base + "/api/images", json={}, headers=_auth(lamp), timeout=T)
                if r.status_code != 200:
                    wrong.append(("save as image", r.status_code, r.text[:60]))
                    continue
                name = r.json()["name"]
                held = requests.get(f"{lamp.base}/api/images/{name}", headers=_auth(lamp), timeout=T)
                if held.status_code != 200 or held.content not in frames:
                    wrong.append(("saved image", held.status_code, held.text[:60]))
                requests.delete(f"{lamp.base}/api/images/{name}", headers=_auth(lamp), timeout=T)
    finally:
        done.set()
        changer.join()
    time.sleep(QUIET)
    applied = _applied(lamp) - applied0
    assert applied >= 20, f"only {applied} packets reached the first lamp"
    assert not wrong, (f"{len(wrong)} wrong in {asked} rounds, {applied} packets applied", wrong[:10])
