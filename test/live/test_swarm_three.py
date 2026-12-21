"""Three lamps in one swarm, scenes started on all of them at the same moment.

With two lamps the one whose scene doesn't count has gone over to the other
scene before its own look is sent. A third lamp still got that look after it
had followed the scene that counts, and showed it, or lost the scene's name.
Timed scenes too: a lamp that heard the last start only through another
lamp kept the one before it.

Needs three unpaired test lamps, LAMP_HOST, LAMP_HOST2 and LAMP_HOST3 (skipped
otherwise) with three effects in common. The swarm is a throwaway one; the
scenes are stored under `zz-test-three...` names and deleted at the end, and
each lamp's look is put back.
"""
import os
import secrets
import threading
import time

import pytest

from conftest import paired
from test_timed_swarm import _state, lamp2  # noqa: F401  (a fixture)

ROUNDS = 21


@pytest.fixture(scope="module")
def lamps(lamp, lamp2):  # noqa: F811
    host = os.environ.get("LAMP_HOST3")
    if not host:
        pytest.skip("LAMP_HOST3 not set")
    with paired(host) as lamp3:
        three = (lamp, lamp2, lamp3)
        before = [_state(l) for l in three]
        body = {"id": secrets.token_hex(8), "key": secrets.token_hex(32), "channel": 0}
        try:
            for l in three:
                assert l.post("/api/swarm", json=body).status_code == 200
            # Every lamp: at the join the members' states cross, and an "off"
            # that arrives last would undo a single lamp's "on".
            for l in three:
                assert l.post("/api/power", json={"on": True}).status_code == 200
            time.sleep(2)
            assert all(_state(l)["on"] for l in three), "the lamps did not all switch on"
            yield three
        finally:
            for l in three:
                l.delete("/api/swarm")
            time.sleep(1)
            for l, s in zip(three, before):
                l.post("/api/color", json={"color": s["color"]})
                l.post("/api/brightness", json={"brightness": s["brightness"]})
                l.post("/api/mode", json={"mode": s["mode"]})
                l.post("/api/power", json={"on": s["on"]})


@pytest.mark.parametrize("timed", [False, True])
def test_three_scenes_started_at_the_same_moment_end_as_one(lamps, timed):
    per_lamp = [{e["name"] for e in l.get("/api/js").json()["effects"] if e["source"] == "script"}
                for l in lamps]
    effects = sorted(n for n in set.intersection(*per_lamp) if n != "noop")[:3]
    assert len(effects) == 3, "the lamps need three effects in common"
    names = [f"zz-test-three{i}" for i in range(3)]
    looks = [(n, effects[i], 60 + 30 * i) for i, n in enumerate(names)]
    apart = []
    try:
        for name, effect, brightness in looks:
            doc = {"mode": "js", "script": effect, "color": [brightness, 100, 200], "brightness": brightness}
            if timed:   # a minute long: still running when it is looked at
                doc["cues"] = [{"at": 60, "brightness": brightness}]
            for l in lamps:
                r = l.put(f"/api/scenes/{name}", json=doc)
                assert r.status_code == 200, r.text
        for n in range(ROUNDS):
            lamps[0].post("/api/play", json={"file": "noop"})
            time.sleep(1.2)
            delays = [(0, 0.02, 0.05, 0.1, 0.15, 0.2, 0.3)[(n * (i + 1)) % 7] for i in range(3)]

            def start(i):
                time.sleep(delays[i])
                lamps[i].post(f"/api/scenes/{names[i]}/activate")

            threads = [threading.Thread(target=start, args=(i,)) for i in range(3)]
            for t in threads:
                t.start()
            for t in threads:
                t.join()
            time.sleep(2.8)
            states = list(map(_state, lamps))
            shown = [(s["scene"], s["current"], s["brightness"]) for s in states]
            running = [bool(s["timeline"]) for s in states]
            if shown[0] not in looks or len(set(shown)) != 1 or running != [timed] * 3:
                apart.append((delays, shown, running))
    finally:
        for l in lamps:
            for name in names:
                l.delete(f"/api/scenes/{name}")
    # a message can be missed by the radio, whatever the lamps do about it
    assert len(apart) <= 1, (f"{len(apart)} of {ROUNDS}", apart)
