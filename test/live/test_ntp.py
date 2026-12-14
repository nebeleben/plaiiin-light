"""Optional NTP time sync: GET/POST /api/ntp.

Pins the settings contract (shape, partial updates, the four 400 messages,
roles) and that a server that never answers cannot slow the lamp down. The
real sync test needs a reachable NTP server: set NTP_SERVER (e.g. the
router's IP), otherwise it is skipped.
"""
import os
import time

import pytest
import requests

TIMEOUT = 10
KEYS = {"enabled", "server", "synced", "lastSyncAgeS", "now"}
BAD_HOST = "server must be a host name or IPv4 address, at most 63 characters"
NO_HOST = "enter a server before switching time sync on"
HOST = "192.168.1.1"


def _get(lamp, token=None):
    r = lamp.get("/api/ntp", token=token)
    assert r.status_code == 200, r.text
    return r.json()


def _post(lamp, body):
    r = lamp.post("/api/ntp", json=body)
    assert r.status_code == 200, r.text
    return r.json()


def _is_int(v):
    return isinstance(v, int) and not isinstance(v, bool)


@pytest.fixture
def restore(lamp):
    before = _get(lamp)
    yield
    # Clear "enabled" first so restoring an off+empty state is never refused.
    lamp.post("/api/ntp", json={"enabled": False})
    lamp.post("/api/ntp", json={"server": before["server"]})
    lamp.post("/api/ntp", json={"enabled": before["enabled"]})


@pytest.fixture
def user_key(lamp):
    r = lamp.post("/api/keys", json={"role": "user", "label": "ntp-test"})
    assert r.status_code == 200, r.text
    key = r.json()
    try:
        yield key["key"]
    finally:
        lamp.delete(f"/api/keys/{key['id']}")


def test_get_shape(lamp):
    doc = _get(lamp)
    assert set(doc) == KEYS
    assert isinstance(doc["enabled"], bool)
    assert isinstance(doc["synced"], bool)
    assert isinstance(doc["server"], str)
    assert doc["lastSyncAgeS"] is None or _is_int(doc["lastSyncAgeS"])
    assert doc["now"] is None or _is_int(doc["now"])
    if not doc["synced"]:
        assert doc["now"] is None


def test_post_stores_and_echoes(lamp, restore):
    # An unchanged POST keeps the running client, so start from other settings.
    _post(lamp, {"enabled": False, "server": "192.168.1.2"})
    on = _post(lamp, {"enabled": True, "server": HOST})
    assert on["enabled"] is True
    assert on["server"] == HOST
    assert on["synced"] is False       # a restart clears it; no sync yet
    again = _get(lamp)
    assert (again["enabled"], again["server"]) == (True, HOST)   # stored, not just echoed

    off = _post(lamp, {"enabled": False})
    assert off["enabled"] is False
    assert off["server"] == HOST       # an unsent field is kept
    assert off["now"] is None


def test_empty_body_object_changes_nothing(lamp, restore):
    before = _get(lamp)
    after = _post(lamp, {})
    assert (after["enabled"], after["server"]) == (before["enabled"], before["server"])


@pytest.mark.parametrize("body,message", [
    ({"server": "bad host"}, BAD_HOST),
    ({"server": "a" * 64}, BAD_HOST),
    ({"server": 5}, BAD_HOST),
    ({"enabled": "yes"}, "enabled must be true or false"),
    ({"enabled": True, "server": ""}, NO_HOST),
])
def test_rejected_post_changes_nothing(lamp, restore, body, message):
    _post(lamp, {"enabled": False, "server": HOST})
    r = lamp.post("/api/ntp", json=body)
    assert r.status_code == 400, r.text
    assert r.json() == {"status": "error", "message": message}
    doc = _get(lamp)
    assert (doc["enabled"], doc["server"]) == (False, HOST)


def test_not_json_is_400(lamp):
    r = requests.post(lamp.base + "/api/ntp", data="nope",
                      headers={"Authorization": f"Bearer {lamp.admin_token}",
                               "Content-Type": "application/json"},
                      timeout=TIMEOUT)
    assert r.status_code == 400, r.text
    assert r.json() == {"status": "error", "message": "body must be a JSON object"}


def test_user_key_reads_but_cannot_change(lamp, restore, user_key):
    assert lamp.get("/api/ntp", token=user_key).status_code == 200
    r = lamp.post("/api/ntp", token=user_key, json={"enabled": False})
    assert r.status_code == 403, r.text


def test_unchanged_post_keeps_the_sync(lamp, restore):
    server = os.environ.get("NTP_SERVER")
    if not server:
        pytest.skip("NTP_SERVER not set")
    _post(lamp, {"enabled": True, "server": server})
    deadline = time.monotonic() + 20
    while time.monotonic() < deadline and not _get(lamp)["synced"]:
        time.sleep(1)
    assert _get(lamp)["synced"], "no sync within 20 s"
    again = _post(lamp, {"enabled": True, "server": server})
    assert again["synced"] is True


def test_unreachable_server_leaves_the_lamp_responsive(lamp, restore):
    _post(lamp, {"enabled": True, "server": "nonexistent.invalid"})
    # The first NTP request and DNS lookup start after a random delay of up
    # to 5 s, so keep probing for 8 s to cover them.
    deadline = time.monotonic() + 8
    while time.monotonic() < deadline:
        t0 = time.monotonic()
        r = lamp.get("/api/state")
        elapsed = time.monotonic() - t0
        assert r.status_code == 200, r.text
        assert elapsed < 2, f"/api/state took {elapsed:.2f} s"
        time.sleep(0.2)
    doc = _get(lamp)
    assert doc["synced"] is False
    assert doc["now"] is None


def test_rapid_changes_end_in_the_last_state(lamp, restore):
    for i in range(10):
        enabled = i % 2 == 0            # True, False, ..., the last one False
        r = lamp.post("/api/ntp", json={"enabled": enabled, "server": HOST})
        assert r.status_code == 200, r.text
    assert _get(lamp)["enabled"] is False


def test_syncs_against_a_real_server(lamp, restore):
    server = os.environ.get("NTP_SERVER")
    if not server:
        pytest.skip("NTP_SERVER not set")
    _post(lamp, {"enabled": True, "server": server})
    doc = None
    deadline = time.monotonic() + 20
    while time.monotonic() < deadline:
        doc = _get(lamp)
        if doc["synced"]:
            break
        time.sleep(1)
    assert doc and doc["synced"], f"no sync within 20 s: {doc}"
    assert abs(doc["now"] - time.time() * 1000) < 2000
    assert 0 <= doc["lastSyncAgeS"] <= 20
