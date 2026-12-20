"""The lamp's own pages (the portal), which the firmware holds gzip-packed.

Each page must arrive as its source in lampos/portal/, with the lamp's own
<meta> tags and auth script put in right before </head>, and as a gzip stream
a strict reader accepts: the lamp writes the checksum of the whole page
itself, from the parts' (send_packed() in main/http_server.c).
"""
import gzip
import pathlib

import pytest
import requests

TIMEOUT = 10
PORTAL = pathlib.Path(__file__).resolve().parents[2] / "portal"
PAGES = {
    "/control": "control.html",
    "/stream": "test.html",
    "/compose": "compose.html",
    "/draw": "draw.html",
    "/js": "js.html",
    "/mqtt": "mqtt.html",
    "/ntp": "ntp.html",
    "/ota": "ota.html",
    "/config": "index.html",
    "/network": "network.html",
    "/api": "api.html",
}
FILES = {"/style.css": "style.css", "/shade-runtime.js": "shade-runtime.js"}


def _raw(lamp, path, token=None):
    """The response as sent, not unpacked: (headers, bytes)."""
    headers = {"Accept": "text/html", "Authorization": f"Bearer {token or lamp.admin_token}"}
    r = requests.get(lamp.base + path, headers=headers, timeout=TIMEOUT, stream=True)
    assert r.status_code == 200, (path, r.status_code)
    return r.headers, r.raw.read(decode_content=False)


@pytest.mark.parametrize("path", sorted(PAGES))
def test_a_page_arrives_whole_with_the_lamps_own_part_in_its_head(lamp, path):
    source = (PORTAL / PAGES[path]).read_bytes()
    cut = source.index(b"</head>")
    headers, sent = _raw(lamp, path)
    assert headers.get("Content-Encoding") == "gzip"
    page = gzip.decompress(sent)   # checks the stream's checksum and length
    own = page[cut:len(page) - (len(source) - cut)]
    assert len(sent) - len(own) < len(source) * 2 / 3, "the page is not sent packed"
    assert page == source[:cut] + own + source[cut:]
    assert own.startswith(b'<meta name="plk-paired" content="true">')
    assert f'<meta name="plk-token" content="{lamp.admin_token}">'.encode() in own
    assert own.endswith(b"</script>")
    # what a browser does: the same page
    headers = {"Accept": "text/html", "Authorization": f"Bearer {lamp.admin_token}"}
    assert requests.get(lamp.base + path, headers=headers, timeout=TIMEOUT).content == page


@pytest.mark.parametrize("path", sorted(FILES))
def test_a_style_or_script_file_arrives_as_its_source(lamp, path):
    source = (PORTAL / FILES[path]).read_bytes()
    headers, sent = _raw(lamp, path)
    assert headers.get("Content-Encoding") == "gzip"
    assert gzip.decompress(sent) == source


def test_a_page_without_the_admin_token_gets_no_token(lamp):
    r = requests.get(lamp.base + "/control", timeout=TIMEOUT)
    assert r.status_code == 200
    assert b'<meta name="plk-paired" content="true">' in r.content
    assert b'<meta name="plk-token"' not in r.content
    assert lamp.admin_token.encode() not in r.content
