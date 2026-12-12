"""Single-button control setting: GET/PUT /api/buttons.

The press gesture itself needs a finger; these tests pin the setting's
contract. `active` must follow the lamp's wiring: only a lamp whose power
button is its ONLY button really gets the double-press gesture.
"""
import pytest

KEYS = {"single", "active", "pwrPin", "nextPin", "prevPin"}


def _get(lamp):
    r = lamp.get("/api/buttons")
    assert r.status_code == 200, r.text
    return r.json()


def _single_wiring(doc):
    return doc["pwrPin"] >= 0 and doc["nextPin"] < 0 and doc["prevPin"] < 0


@pytest.fixture
def restore(lamp):
    before = _get(lamp)["single"]
    yield
    lamp.put("/api/buttons", json={"single": before})


def test_get_reports_setting_and_wiring(lamp):
    doc = _get(lamp)
    assert set(doc) == KEYS
    assert isinstance(doc["single"], bool) and isinstance(doc["active"], bool)
    for k in ("pwrPin", "nextPin", "prevPin"):
        assert isinstance(doc[k], int) and not isinstance(doc[k], bool)
    assert doc["active"] == (doc["single"] and _single_wiring(doc))


def test_put_switches_it_on_and_off(lamp, restore):
    r = lamp.put("/api/buttons", json={"single": True})
    assert r.status_code == 200, r.text
    on = r.json()
    assert on["single"] is True
    assert on["active"] == _single_wiring(on)
    assert _get(lamp) == on                      # stored, not just echoed

    r = lamp.put("/api/buttons", json={"single": False})
    assert r.status_code == 200, r.text
    off = r.json()
    assert off["single"] is False and off["active"] is False
    assert _get(lamp) == off


@pytest.mark.parametrize("body", [{"single": "yes"}, {"single": 1}, {}, {"other": True}])
def test_put_rejects_a_non_boolean_and_changes_nothing(lamp, restore, body):
    lamp.put("/api/buttons", json={"single": True})
    r = lamp.put("/api/buttons", json=body)
    assert r.status_code == 400, r.text
    assert r.json() == {"status": "error", "message": "single must be true or false"}
    assert _get(lamp)["single"] is True


def test_put_needs_admin(lamp, restore):
    r = lamp.post("/api/keys", json={"role": "creator", "label": "buttons-test"})
    assert r.status_code == 200, r.text
    key = r.json()
    try:
        assert lamp.get("/api/buttons", token=key["key"]).status_code == 200
        assert lamp.put("/api/buttons", token=key["key"], json={"single": True}).status_code == 403
    finally:
        lamp.delete(f"/api/keys/{key['id']}")
