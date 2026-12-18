"""Live tests against a real lamp.

Requirements: pytest, requests, websocket-client.

Set LAMP_HOST to an UNPAIRED test lamp (e.g. LAMP_HOST=192.168.178.195).
The session fixture pairs it, hands the tests an admin client, and always
unpairs again on teardown (which also drops every share key), so the lamp is
left unpaired even when a test fails.
"""
import contextlib
import os
import tempfile
import time

import pytest
import requests

TIMEOUT = 10


class LampClient:
    def __init__(self, host, admin_token):
        self.base = f"http://{host}"
        self.admin_token = admin_token

    def request(self, method, path, token=None, json=None):
        tok = self.admin_token if token is None else token
        headers = {"Authorization": f"Bearer {tok}"} if tok else {}
        return requests.request(method, self.base + path, headers=headers,
                                json=json, timeout=TIMEOUT)

    def get(self, path, token=None):
        return self.request("GET", path, token=token)

    def post(self, path, token=None, json=None):
        return self.request("POST", path, token=token, json=json)

    def put(self, path, token=None, json=None):
        return self.request("PUT", path, token=token, json=json)

    def patch(self, path, token=None, json=None):
        return self.request("PATCH", path, token=token, json=json)

    def delete(self, path, token=None):
        return self.request("DELETE", path, token=token)


def _token_file(host):
    return os.path.join(tempfile.gettempdir(), f"lamp-test-token-{host}")


def _unpair(host, token):
    r = requests.delete(f"http://{host}/api/pair", headers={"Authorization": f"Bearer {token}"},
                        timeout=TIMEOUT)
    assert r.ok, f"unpair failed: {r.status_code} {r.text}"
    os.remove(_token_file(host))


@contextlib.contextmanager
def clock_set(client):
    """With NTP_SERVER set the lamp gets its time from there during the run: a
    lamp fresh from a factory reset knows no time server, and some tests need
    the clock. Every lamp of a run: of two swarm members, the one without a
    clock starts a timed scene on arrival, the other half a second later."""
    server = os.environ.get("NTP_SERVER")
    before = client.get("/api/ntp").json() if server else {}
    if not server or before.get("enabled"):
        yield
        return
    r = client.post("/api/ntp", json={"server": server, "enabled": True})
    assert r.status_code == 200, r.text
    end = time.time() + 40
    while not client.get("/api/ntp").json().get("synced") and time.time() < end:
        time.sleep(1)
    try:
        yield
    finally:
        client.post("/api/ntp", json={"enabled": False})
        client.post("/api/ntp", json={"server": before.get("server", "")})


@contextlib.contextmanager
def paired(host):
    """Pairs an unpaired test lamp and unpairs it at the end. The token is kept
    in a file meanwhile: a run that is killed can't unpair, and without the
    token only a factory reset at the lamp helps. The next run picks it up.
    With NTP_SERVER set the lamp also has the time during the run (clock_set)."""
    base = f"http://{host}"
    path = _token_file(host)
    state = requests.get(base + "/api/pair", timeout=TIMEOUT).json()
    if state.get("mode") != "unpaired" and os.path.exists(path):
        with open(path) as f:
            _unpair(host, f.read())
        state = requests.get(base + "/api/pair", timeout=TIMEOUT).json()
    assert state.get("mode") == "unpaired", f"test lamp {host} must be unpaired, got {state}"
    r = requests.post(base + "/api/pair", timeout=TIMEOUT)
    r.raise_for_status()
    token = r.json()["token"]
    with open(os.open(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600), "w") as f:
        f.write(token)
    try:
        client = LampClient(host, token)
        with clock_set(client):
            yield client
    finally:
        _unpair(host, token)


@pytest.fixture(scope="session")
def lamp():
    host = os.environ.get("LAMP_HOST")
    if not host:
        pytest.skip("LAMP_HOST not set")
    with paired(host) as client:
        yield client
