"""Custom forms on a real lamp: GET/PUT/DELETE /api/form, POST /api/form/check.

A form only works on a lamp running the `strip` build. Against any other build
the strip tests skip and the "needs the strip firmware" test runs instead.

Set FORM_COUNT=1 to also run the tests that change the lamp's LED count: they
restart the lamp four times and put the count back at the end. The lamp needs
at least 150 LEDs for the forms used here (ring 24 + matrix 8x8 + strips), 160
for the count tests. A lamp whose stored form is not applied is left alone.

What these tests cannot see is the light itself. By eye, with FORM_A stored:
`segments` shows each segment in its own colour with its first LED white, and
a frame whose first pixel is red lights the fourth LED on the wire (ring top 3).
"""
import contextlib
import os
import time

import pytest
import requests
import websocket

from conftest import TIMEOUT

MIN_LEDS = 150
MIN_LEDS_COUNT = 160      # form_b of 11 fewer still needs its last strip
COUNT_TESTS = os.environ.get("FORM_COUNT") == "1"


def form_a(n):
    return ("name Live A\n"
            "ring 24 top 3\n"
            "matrix 8x8 start bottom-left zigzag\n"
            f"strip {n - 88} reversed\n"
            "note The ring sits on top of the matrix.\n")


def form_b(n):
    """Same total as form_a, another order."""
    return ("name Live B\n"
            "strip 60\n"
            "ring 24\n"
            "matrix 8x8 columns\n"
            f"strip {n - 148}\n")


def raw(lamp, method, path, body, token=None):
    """A request with a raw text body (LampClient only sends JSON)."""
    tok = lamp.admin_token if token is None else token
    data = body.encode() if isinstance(body, str) else body
    return requests.request(method, lamp.base + path, data=data, timeout=TIMEOUT,
                            headers={"Authorization": f"Bearer {tok}",
                                     "Content-Type": "text/plain"})


def form(lamp):
    r = lamp.get("/api/form")
    assert r.status_code == 200, r.text
    return r.json()


def info(lamp):
    return lamp.get("/api").json()


def health(lamp):
    return lamp.get("/api/health").json()


def settle(lamp):
    """boot_guard: never two quick restarts. Returns the uptime, for wait_back."""
    while True:
        up = health(lamp)["uptime"]
        if up >= 15:
            return up
        time.sleep(1)


def wait_back(lamp, before):
    """Waits for the restart after a request sent at uptime `before` (from
    settle); returns the health of the restarted lamp."""
    end = time.time() + 90
    while time.time() < end:
        try:
            h = health(lamp)
            if h["uptime"] < before:
                return h
        except (requests.RequestException, ValueError):
            pass
        time.sleep(1)
    raise AssertionError("the lamp did not restart and come back")


def set_count_on_config_page(lamp, n):
    """The config page's own post; the lamp restarts two seconds later."""
    up = settle(lamp)
    r = requests.post(lamp.base + "/config", data={"led_count": str(n)}, timeout=TIMEOUT,
                      headers={"Authorization": f"Bearer {lamp.admin_token}"})
    assert r.status_code == 200, r.text
    return wait_back(lamp, up)


def put_form(lamp, text, set_count=None):
    path = "/api/form" if set_count is None else f"/api/form?setCount={set_count}"
    return raw(lamp, "PUT", path, text)


@contextlib.contextmanager
def ai_key(lamp, perms):
    r = lamp.post("/api/keys", json={"role": "ai", "label": "form-test", "perms": perms})
    assert r.status_code == 200, r.text
    e = r.json()
    try:
        yield e["key"]
    finally:
        lamp.delete(f"/api/keys/{e['id']}")


# ---------- any other build ---------------------------------------------------


def test_other_builds_refuse_a_form(lamp):
    r = lamp.get("/api/form")
    if r.status_code == 404:
        pytest.skip("the lamp's firmware knows no forms")
    f = r.json()
    if f["supported"]:
        pytest.skip("the lamp runs the strip build")
    assert f["custom"] is False and f["applied"] is False, f
    assert len(f["segments"]) == 1, f
    build = info(lamp)["lampForm"]
    want = {"error": "forms need the strip firmware", "build": build}
    for r in (put_form(lamp, f"name T\nstrip {f['count']}\n"),
              raw(lamp, "POST", "/api/form/check", f"name T\nstrip {f['count']}\n"),
              lamp.delete("/api/form")):
        assert r.status_code == 409, r.text
        assert r.json() == want, r.text
    assert info(lamp)["customForm"] is False


# ---------- the strip build ---------------------------------------------------


def _restore(lamp, n, f, state, playing, had_segments, drawing):
    """Puts the LED count, the form, the drawing and the light back. Every step
    runs even when an earlier one fails; returns what went wrong. `drawing` is
    the stored drawing's bytes, None when the lamp had none."""
    problems = []

    def step(what, call):
        try:
            r = call()
            if r is not None and r.status_code != 200:
                problems.append(f"{what}: {r.status_code} {r.text[:80]}")
        except Exception as e:   # noqa: BLE001 - the next step must still run
            problems.append(f"{what}: {e!r}")

    end = time.time() + 90      # a test may have failed while the lamp restarts
    while time.time() < end:
        try:
            health(lamp)
            break
        except (requests.RequestException, ValueError):
            time.sleep(1)

    def count_back():
        if info(lamp)["ledCount"] != n:
            set_count_on_config_page(lamp, n)
        assert info(lamp)["ledCount"] == n

    step("LED count", count_back)
    if f["custom"]:
        step("form", lambda: put_form(lamp, f["text"]))
    else:
        step("form", lambda: lamp.delete("/api/form"))
    if drawing is None:
        step("drawing", lambda: lamp.delete("/api/frame"))
    else:
        step("drawing", lambda: raw(lamp, "POST", "/api/frame", drawing))
    step("mode", lambda: lamp.post("/api/mode", json={"mode": state["mode"]}))
    if playing:
        step("effect", lambda: lamp.post("/api/play", json={"file": playing}))

    def segments_gone():
        if not had_segments and "segments" in lamp.get("/api/js").json()["scripts"]:
            return lamp.delete("/api/js/segments")

    step("segments effect", segments_gone)
    step("colour", lambda: lamp.post("/api/color", json={"color": state["color"]}))
    step("brightness", lambda: lamp.post("/api/brightness",
                                         json={"brightness": state["brightness"]}))
    step("power", lambda: lamp.post("/api/power", json={"on": state["on"]}))
    return problems


@pytest.fixture(scope="module")
def count(lamp):
    """The lamp's LED count. Skips on a lamp these tests should not touch, and
    puts the count, the form and the light back at the end."""
    r = lamp.get("/api/form")
    if r.status_code == 404:
        pytest.skip("the lamp's firmware knows no forms")
    f = r.json()
    if not f["supported"]:
        pytest.skip("forms need a lamp running the strip build")
    if f["custom"] and not f["applied"]:
        pytest.skip("the lamp's stored form is not applied; these tests would replace it")
    n = info(lamp)["ledCount"]
    if n < MIN_LEDS:
        pytest.skip(f"the forms used here need {MIN_LEDS} LEDs, the lamp has {n}")
    state = lamp.get("/api/state").json()
    js = lamp.get("/api/js").json()
    held = lamp.get("/api/frame")
    drawing = held.content if held.status_code == 200 else None
    yield n
    problems = _restore(lamp, n, f, state, js.get("playing"), "segments" in js["scripts"], drawing)
    assert not problems, f"the lamp was not left as found: {problems}"


def test_a_lamp_without_a_form_is_one_strip(lamp, count):
    f = form(lamp)
    if f["custom"]:
        pytest.skip("the lamp already has a form")
    assert f["applied"] is False and f["name"] == "" and f["text"] == "", f
    assert f["icon"] == ""
    assert f["count"] == count
    assert f["segments"] == [{"kind": "strip", "count": count, "w": count, "h": 1, "first": 0}]
    assert info(lamp)["customForm"] is False


def test_a_form_of_the_same_count_applies_at_once(lamp, count):
    before = health(lamp)
    r = put_form(lamp, form_a(count))
    assert r.status_code == 200, r.text
    assert r.json() == {"status": "ok", "restart": False, "segmentsEffect": True}

    f = form(lamp)
    assert f["custom"] is True and f["applied"] is True, f
    assert f["name"] == "Live A" and f["count"] == count
    assert f["text"] == form_a(count)
    assert f["note"] == "The ring sits on top of the matrix."
    assert [(s["kind"], s["count"], s["w"], s["h"], s["first"]) for s in f["segments"]] == [
        ("ring", 24, 24, 1, 0), ("matrix", 64, 8, 8, 24), ("strip", count - 88, count - 88, 1, 88)]

    i = info(lamp)
    assert i["customForm"] is True and i["formName"] == "Live A"
    assert i["ledCount"] == count and i["logicalW"] == count and i["logicalH"] == 1

    p = lamp.get("/api/form-prompt").json()
    assert p["effective"].startswith("PHYSICAL FORM: Live A (custom form, 3 segments, "), p
    assert "segments" in lamp.get("/api/js").json()["scripts"]

    time.sleep(1.5)
    after = health(lamp)
    assert after["uptime"] > before["uptime"] and after["resetReason"] == before["resetReason"]


@pytest.mark.parametrize("text,line,message", [
    ("name Bad\nblob 5\n", 2, "unknown keyword 'blob'"),
    ("name Bad\n", 0, "no segment"),
    ("name Bad\nstrip 5\nring 8 top 8\n", 3, "top needs a number below 8"),
    (b"name Bad\nstrip 5\n# \x01\n", 3, "invalid character"),
    (b"name B\xffd\nstrip 5\n", 1, "invalid character"),
])
def test_bad_text_is_refused_and_stores_nothing(lamp, count, text, line, message):
    stored = form(lamp)
    put = put_form(lamp, text)
    check = raw(lamp, "POST", "/api/form/check", text)
    for r in (put, check):
        assert r.status_code == 400, r.text
        assert r.json() == {"error": message, "line": line}, r.text
    assert put.json() == check.json()
    assert form(lamp) == stored


ICON = ["M12 3V21", "M4.2 7.5L19.8 16.5", "M19.8 7.5l-15.6 9a1 1 0 01.5.5"]


def test_a_form_carries_its_icon(lamp, count):
    text = form_a(count) + "".join(f"icon {p}\n" for p in ICON)
    assert put_form(lamp, text).status_code == 200
    f = form(lamp)
    assert f["icon"] == " ".join(ICON) and f["text"] == text
    assert put_form(lamp, form_a(count)).status_code == 200
    assert form(lamp)["icon"] == ""


def test_a_bad_icon_is_refused_with_its_line(lamp, count):
    before = form(lamp)
    text = form_a(count) + "icon M1 1\nicon 5 5\n"
    line = text.count("\n")
    for r in (put_form(lamp, text), raw(lamp, "POST", "/api/form/check", text)):
        assert r.status_code == 400
        assert r.json() == {"error": "icon line must start with a command", "line": line}
    assert form(lamp) == before


def test_check_answers_the_segments_and_stores_nothing(lamp, count):
    stored = form(lamp)
    r = raw(lamp, "POST", "/api/form/check", form_b(count))
    assert r.status_code == 200, r.text
    c = r.json()
    assert c["ok"] is True and c["name"] == "Live B" and c["count"] == count, c
    assert [(s["kind"], s["first"]) for s in c["segments"]] == [
        ("strip", 0), ("ring", 60), ("matrix", 84), ("strip", 148)]
    # A text of another total is fine for the check: it only reads the text.
    other = raw(lamp, "POST", "/api/form/check", "name Small\nring 12\n")
    assert other.status_code == 200 and other.json()["count"] == 12, other.text
    assert form(lamp) == stored


def test_replacing_the_form_keeps_the_effect_running(lamp, count):
    assert put_form(lamp, form_a(count)).status_code == 200
    assert lamp.post("/api/power", json={"on": True}).status_code == 200
    assert lamp.post("/api/mode", json={"mode": "js"}).status_code == 200
    assert lamp.post("/api/play", json={"file": "segments"}).status_code == 200
    time.sleep(2)
    before = health(lamp)
    assert lamp.get("/api/js").json()["playing"] == "segments"

    r = put_form(lamp, form_b(count))
    assert r.status_code == 200 and r.json()["restart"] is False, r.text
    time.sleep(2)
    assert lamp.get("/api/js").json()["playing"] == "segments"
    s = lamp.get("/api/state").json()
    assert s["on"] is True and s["mode"] == "js" and s["fps"] > 0, s
    f = form(lamp)
    assert f["name"] == "Live B" and f["applied"] is True, f
    after = health(lamp)
    assert after["uptime"] > before["uptime"] and after["resetReason"] == before["resetReason"]
    assert after["safeBoot"] is False


def test_a_stream_and_a_drawing_take_the_lamps_count(lamp, count):
    """What lights up is for the eye; here only that both paths take `count` pixels."""
    assert put_form(lamp, form_a(count)).status_code == 200
    pixels = bytes([255, 0, 0]) + bytes(3 * (count - 1))

    url = lamp.base.replace("http://", "ws://") + f"/ws?token={lamp.admin_token}"
    ws = websocket.create_connection(url, timeout=5)
    try:
        for _ in range(10):
            ws.send_binary(bytes([0x01, count >> 8, count & 0xFF]) + pixels)
            time.sleep(0.05)
        ws.ping(b"form")
        op, _ = ws.recv_data(control_frame=True)
        assert op == websocket.ABNF.OPCODE_PONG
    finally:
        ws.close()
    time.sleep(1)

    r = raw(lamp, "POST", "/api/frame", pixels)
    assert r.status_code == 200, r.text
    short = raw(lamp, "POST", "/api/frame", pixels[:-3])
    assert short.status_code == 400, short.text
    assert f"({count}x1x3)" in short.text
    assert health(lamp)["safeBoot"] is False


def test_a_form_stored_while_off_shows_after_power_on(lamp, count):
    assert lamp.post("/api/power", json={"on": False}).status_code == 200
    time.sleep(1)
    r = put_form(lamp, form_b(count))
    assert r.status_code == 200 and r.json()["restart"] is False, r.text
    assert lamp.get("/api/state").json()["on"] is False
    assert lamp.post("/api/power", json={"on": True}).status_code == 200
    time.sleep(1)
    assert lamp.get("/api/state").json()["on"] is True
    f = form(lamp)
    assert f["name"] == "Live B" and f["applied"] is True, f
    h = health(lamp)
    assert h["safeBoot"] is False and h["resetReason"] != "panic", h


def test_an_ai_key_reads_a_form_but_never_stores_one(lamp, count):
    assert put_form(lamp, form_a(count)).status_code == 200
    stored = form(lamp)
    with ai_key(lamp, ["control", "effects", "images", "scenes", "stream", "ota", "rename"]) as tok:
        assert lamp.get("/api/form", token=tok).status_code == 200
        assert raw(lamp, "PUT", "/api/form", form_b(count), token=tok).status_code == 403
        assert lamp.delete("/api/form", token=tok).status_code == 403
    assert form(lamp) == stored


# ---------- the LED count (these restart the lamp) -----------------------------


@pytest.fixture
def count_change(count):
    if not COUNT_TESTS:
        pytest.skip("set FORM_COUNT=1 to run (changes the LED count, restarts the lamp)")
    if count < MIN_LEDS_COUNT:
        pytest.skip(f"the count tests need {MIN_LEDS_COUNT} LEDs, the lamp has {count}")
    return count


def test_another_total_needs_the_agreed_count(lamp, count_change):
    count = count_change
    small = count - 11
    assert put_form(lamp, form_a(count)).status_code == 200
    stored = form(lamp)
    # A drawing of the old size, and the lamp set to show its drawing: after the
    # count change the lamp must not offer or show it (it would be scrambled).
    assert raw(lamp, "POST", "/api/frame", bytes([0, 0, 255]) * count).status_code == 200
    assert lamp.post("/api/mode", json={"mode": "frame"}).status_code == 200
    assert lamp.get("/api/frame").status_code == 200

    for agreed in (None, small + 1, count):
        r = put_form(lamp, form_b(small), set_count=agreed)
        assert r.status_code == 409, r.text
        assert r.json() == {"error": "count", "current": count, "new": small}
        assert form(lamp) == stored

    up = settle(lamp)
    r = put_form(lamp, form_b(small), set_count=small)
    assert r.status_code == 200, r.text
    assert r.json()["restart"] is True
    h = wait_back(lamp, up)
    assert h["resetReason"] == "sw" and h["safeBoot"] is False, h
    i = info(lamp)
    assert i["ledCount"] == small and i["logicalW"] == small and i["logicalH"] == 1, i
    assert i["customForm"] is True and i["formName"] == "Live B"
    f = form(lamp)
    assert f["applied"] is True and f["count"] == small and f["name"] == "Live B", f
    assert lamp.get("/api/frame").status_code == 404      # the old drawing is not offered
    assert lamp.get("/api/state").json()["mode"] == "frame"

    up = settle(lamp)
    r = put_form(lamp, form_a(count), set_count=count)
    assert r.status_code == 200 and r.json()["restart"] is True, r.text
    h = wait_back(lamp, up)
    assert h["resetReason"] == "sw" and h["safeBoot"] is False, h
    assert info(lamp)["ledCount"] == count
    f = form(lamp)
    assert f["applied"] is True and f["name"] == "Live A" and f["count"] == count, f
    assert lamp.get("/api/frame").status_code == 200      # its size fits again


def test_a_count_set_on_the_config_page_parks_the_form(lamp, count_change):
    count = count_change
    assert put_form(lamp, form_a(count)).status_code == 200

    h = set_count_on_config_page(lamp, count - 1)
    assert h["safeBoot"] is False, h
    f = form(lamp)
    assert f["custom"] is True and f["applied"] is False, f
    assert f["name"] == "Live A" and f["text"] == form_a(count)
    i = info(lamp)
    assert i["ledCount"] == count - 1 and i["customForm"] is False, i

    h = set_count_on_config_page(lamp, count)
    assert h["safeBoot"] is False, h
    f = form(lamp)
    assert f["custom"] is True and f["applied"] is True and f["name"] == "Live A", f
    assert info(lamp)["customForm"] is True


# ---------- removing (keep last) ----------------------------------------------


def test_removing_the_form_keeps_the_count(lamp, count):
    assert put_form(lamp, form_a(count)).status_code == 200
    r = lamp.delete("/api/form")
    assert r.status_code == 200 and r.json() == {"status": "ok"}, r.text
    f = form(lamp)
    assert f["custom"] is False and f["applied"] is False and f["text"] == "", f
    assert f["segments"] == [{"kind": "strip", "count": count, "w": count, "h": 1, "first": 0}]
    i = info(lamp)
    assert i["ledCount"] == count and i["logicalW"] == count and i["customForm"] is False
    assert lamp.delete("/api/form").status_code == 200   # nothing stored: still fine
