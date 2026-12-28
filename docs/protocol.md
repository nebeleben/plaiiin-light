# PlaiiinLightOS protocol contract

This document is the **canonical wire contract** between any client and a
PlaiiinLightOS lamp. The firmware is licensed under Apache 2.0
(`lampos/LICENSE`); the protocol below is the surface anyone can target to
build their own client app, command-line tool, or home-automation bridge.

If you find a behavior in the official apps that isn't documented here, it
is **not** part of the contract — please open an issue.

> **Status.** Stable. `apiVersion` is a semantic version (currently
> `"1.6.0"`); the **major** component bumps on a breaking change, minor on
> additive ones. Breaking changes are announced in this document's changelog.

## Companion docs (authoritative for each subsystem)

- [`sharing-api.md`](sharing-api.md) — role-based access control, share-key
  endpoints, multi-user model.
- [`wormhole-api.md`](wormhole-api.md) — render-mode contract for
  `wormhole`-form lamps, ring geometry, `/api/wormhole` endpoints.
- [`ble-share.md`](ble-share.md) — client-to-client BLE share-key handoff.
  Does not involve the firmware.

The current file is the entry point; the specs above are normative for
their respective topics.

## Transports

A lamp speaks three transports. Every client uses some subset.

| Transport | Default port | When to use |
|---|---|---|
| HTTP (REST) | 80 | Discovery, config, state, scripts, OTA. |
| WebSocket   | 80 at `/ws` | Continuous pixel streaming. Binary frames. |
| BLE GATT    | n/a | Onboarding (no WiFi yet), low-power control. |

mDNS: the lamp advertises on both `_plaiiinlight._tcp` and `_http._tcp`
(Bonjour / DNS-SD). The TXT record carries `vendor`, `node` (node name),
`fw` (firmware version), `api` (API version), `lamp` (lamp type), `path`
(`/api`), `paired` (`0`/`1`), and `id` (stable per-lamp id — the
factory MAC as 12 lowercase hex; survives renames). Richer identity
(form, geometry, LED count) is read from `GET /api` after discovery.

The name a router lists the lamp under (the DHCP hostname) is separate:
`plaiiinlamp-<node name>`, lowercase, with anything outside `a-z0-9` as a
dash and cut at 32 characters. The mDNS host stays `<node name>.local`.

A lamp that's a **swarm** member also speaks a fourth, lamp-to-lamp-only
wire format over raw ESP-NOW broadcast — not a client transport, so it
isn't in the table above. See
[Swarm mode](#swarm-mode-esp-now-plsw-v1) below.

## Authentication

A lamp is in one of two pairing modes:

- **unpaired** (default) — no auth. Any client on the LAN may call any
  endpoint.
- **paired** — every request must carry the bearer token from
  `POST /api/pair`. WebSocket clients pass the token via the
  `?token=<…>` query parameter on the upgrade request.

[`sharing-api.md`](sharing-api.md) defines a finer-grained role model (`user`,
`creator`, `admin`, plus the permission-scoped `ai` key) layered on top, plus the multi-key store and
`/api/whoami`. New clients should target the role model; legacy "admin
only" behavior is what a single `pair_token` gets you.

The stable id (`id` over BLE/mDNS, `deviceId` over HTTP) is the factory
MAC, not a secret, and must never be used as an authentication or
authorization token. Likewise, clients trust mDNS identity (name, host,
`id`) only as far as the LAN itself is trusted — a spoofed record can
redirect a client to the wrong host, which is the same trust already
placed in the plain name→host mapping.

## HTTP API

Stable endpoints. Newer endpoints are added in the companion specs.

### Discovery & state

| Method | Path | Returns / Body |
|---|---|---|
| GET  | `/api`              | Device info — `vendor`, `apiVersion`, `firmwareVersion`, `nodeName`, `deviceId`, `ledPin`, `ledClkPin`, `ledCount`, `ledType`, `lampType`, `lampForm`, `modelName`, `modelVersion`, `physicalW/H`, `logicalW/H`, `pixelGroupW/H`, `rotation`, `origin`, `serpentine`, `serpentineAxis`, button pins, `timedScenes` (whether the lamp plays timed scenes), `customForm` (a custom form is applied; see Custom forms) and `formName` (its name, `""` without one). |
| GET  | `/api/state`        | `{on, color:[r,g,b], mode, brightness, currentScript?, scene?, timeline?}` — `scene` (2.7.0): the scene last activated, while the lamp still shows it, else `null` (see [Scenes](#scenes-apiscenes)); `timeline`: where a running timed scene is, else `null` (see [Timed scenes](#scenes-apiscenes)) |
| GET  | `/api/whoami`       | `{role, paired}` — see sharing-api; an `ai` key also gets `{perms, maxBrightness, onlyWhenOn}`. |
| GET  | `/api/openapi.json` | The whole HTTP contract as **OpenAPI 3** (source: [`openapi.json`](openapi.json)), served `Content-Encoding: gzip`. No auth — so an AI agent or tool-binding client can bind every operation from the lamp itself, before pairing. |
| GET  | `/api/pair`         | `{paired:bool, hasToken:bool}` (no auth). |
| POST | `/api/pair`         | Mint or rotate the admin token. Body empty when unpaired (bootstrap), or `Authorization: Bearer <current>` when paired (rotate). Returns `{token}`. |
| DELETE | `/api/pair`       | Unpair the lamp. Requires the current admin token. |
| PATCH | `/api/keys/<id>`   | Admin. Edit an AI share key: any of `{perms, maxBrightness, onlyWhenOn, label}`; returns the entry. Other key routes (`/api/keys*`) are in [`sharing-api.md`](sharing-api.md). |

### Control

| Method | Path | Body |
|---|---|---|
| POST | `/api/power`       | `{on: bool}` |
| POST | `/api/color`       | `{colors: [[r,g,b], …]}` — one entry per logical LED, **or** the fill form `{color: [r,g,b]}` — paints every LED that colour (clamped 0–255). Either form also sets the base colour JS scripts tint from; in `js`/`frame` mode only the base colour changes (the framebuffer belongs to the content). |
| POST | `/api/brightness`  | `{brightness: 0..255}` (persisted to NVS). Returns the applied value — an AI key's brightness cap lowers it. |
| POST | `/api/name`        | `{name}` — 1..32 bytes. Admin, or an AI key with `rename`. Stores the node name, replies `{status, rebooting:true}`, reboots ~800 ms later. |
| GET  | `/api/brightness`  | `{brightness}` |
| POST | `/api/mode`        | `{mode: "stream" \| "api" \| "js" \| "frame"}` |
| GET  | `/api/limits`      | `{maxBrightness, maxCurrentMa}` |
| POST | `/api/limits`      | Any subset of `{maxBrightness, maxCurrentMa}`. |
| GET  | `/api/grid`        | `{pixelGroupW, pixelGroupH, physicalW, physicalH, logicalW, logicalH}` |
| POST | `/api/grid`        | `{pixelGroupW, pixelGroupH}` — set pixel grouping (persisted to NVS). |
| GET  | `/api/base_color`  | `{color:[r,g,b]}` — the base color JS scripts blend onto (read-only; set it via `/api/color`). |
| GET  | `/api/fade`        | `{onMs, offMs}` — power-on / power-off fade durations. |
| POST | `/api/fade`        | Any subset of `{onMs, offMs}`. |
| GET  | `/api/ap_js`       | `{name}` — script auto-played while the lamp is in provisioning-AP mode. |
| POST | `/api/ap_js`       | `{name}` |

### Local JS scripts

| Method | Path | Body / Returns |
|---|---|---|
| GET    | `/api/js`             | `{scripts:[…], playing:<name>\|null, effects:[{name, description, tags:[…], source:"hardcoded"\|"script"}]}` — `effects` is additive (same order as `scripts`) and is what an agent picks by: an effect's metadata comes from `// @description …` / `// @tags a,b` header lines, falling back to its leading comment block. |
| GET    | `/api/js/<name>`      | Raw JS source. |
| PUT    | `/api/js/<name>`      | Raw JS source. Validated + eval'd once before write. `<name>`: 1–32 of `A-Z a-z 0-9 _ - .`, not starting with `.`; otherwise 400 `bad effect name (1-32 of A-Z a-z 0-9 _ - .)`. |
| DELETE | `/api/js/<name>`      | — |
| POST   | `/api/play`           | `{file:"<name>", fps:<n>}` — load and run. |
| POST   | `/api/stop`           | Stop JS playback. |

The script contract is `function shade(x, y, idx, frame, base, params)` —
each call emits one pixel via `emit()` / `emitBright()` / `emitHSV()`. The
shared `lampos/portal/shade-runtime.js` runtime is the reference
implementation used by the firmware and every client's preview.

A script also gets eight values that tell it which part of the lamp a pixel
belongs to:

- `seg`: the segment number, from 0.
- `segs`: the number of segments.
- `kind`: 0 for a strip, 1 for a ring, 2 for a matrix.
- `sx`, `sy`: the pixel's position inside its segment.
- `sw`, `sh`: the size of the segment.
- `sidx`: the pixel's index inside its segment.

Without a custom form the whole grid is one segment. A script's own variable
of the same name wins.

### Scenes (`/api/scenes`)

A **scene** is a named, saved snapshot of what the lamp shows, recalled in
one call. Stored on the lamp (SPIFFS, up to 32), so it works for
every client, for an AI agent, for Home Assistant and for the swarm. The
document is plain JSON; every field is optional and an absent field means
"leave as is" (so a partial scene that only sets a mood colour is valid):

```json
{ "mode": "js", "script": "blaze", "params": { "speed": 2 },
  "image": "img-003", "color": [255, 140, 40], "brightness": 120 }
```

`script` implies `js` mode and `image` implies `frame` mode; `mode` is only
used when neither is given (e.g. `api` + `color` for a solid scene).
Scenes survive reboots and OTA but are wiped by a full factory reset.

**Power is not part of a scene.** Activating one leaves the lamp on or off,
just as changing the effect does; on an off lamp the scene's content shows at
the next power-on. Capture doesn't record power. An explicit `"on": true|false`
written with `PUT` is still honoured, for integrations that want a deliberate
"good night" (or "wake up") scene; the apps never write it.

| Method | Path | Role | Body / Returns |
|---|---|---|---|
| GET    | `/api/scenes`                  | user    | `{scenes:[{name, scene}]}` — every scene with its document (sent in chunks, one document at a time; a corrupt file is skipped). |
| GET    | `/api/scenes/<name>`           | user    | The document. |
| PUT    | `/api/scenes/<name>`           | creator | The document (validated, overwrites; at most 4096 bytes). `507` at the cap, and when the storage is full. A timeline in the document is checked too (see below); `503` `out of memory` when the lamp has no memory free to check it (nothing is stored; try again). |
| DELETE | `/api/scenes/<name>`           | creator | — |
| POST   | `/api/scenes/<name>/capture`   | creator | Snapshot the lamp's **current** state under `<name>`; returns `{status, name, scene}`. Onto a scene that has a timeline (`cues` or `loop`) it answers `409` `scene has a timeline: capture to a new name`, writes nothing and ends no run (also on lamps without `timedScenes`). |
| POST   | `/api/scenes/<name>/activate`  | user    | Apply it. Optional body `{startAt, on}` (see [Starting a scene](#starting-a-scene-startat-on)). Returns `{status, scene, timed, clock, power}`; `404` for a missing scene/script/image. |

**Timed scenes.** A scene may also carry a timeline: `cues` (0 to 16 objects),
`loop` and `fade`. Storing and checking such documents is always built in;
whether the lamp can play them is `timedScenes` in `GET /api`.

```json
{ "script": "blaze", "params": {"speed": 2}, "color": [255,140,40], "brightness": 120,
  "fade": 2, "loop": 3600,
  "cues": [ { "at": 20, "fade": 3, "script": "calm" },
            { "at": 1800, "fade": 600, "color": [40,80,255] } ] }
```

- A cue has `at` (seconds from the start, above 0, at most 86400, strictly
  ascending), an optional `fade` (seconds, 0 to 3600) and any of `on`, `mode`,
  `script`, `params`, `image`, `color`, `brightness`. An absent field means keep.
- `loop`: 1 to 3600 seconds; absent = the scene runs once. The scene's own
  `fade` (0 to 3600) needs `loop` and must end before the first cue. With a
  loop every cue starts before it ends and finishes fading by then.
- Times are kept to 0.1 s. At most 16 tunes (`params` entries) per look, 16
  cues, 4096 bytes per document (`scene too large` otherwise), 32 scenes.
- A `PUT` whose document has none of `cues`, `loop`, `fade` replaces the other
  fields and **keeps the stored timeline**. `"cues": []` without `loop` and
  `fade` is a plain document: it removes the stored timeline, the lamp
  stores it without `cues`, and no timeline rule applies to it (a plain
  scene may have more than 16 `params` and long names, as before).
- Refusals are `400` with the text in `error`, exactly one of:
  `cues must be an array of at most 16 objects`,
  `cue.at must be a number above 0 and at most 86400`, `cue times must rise`,
  `fade must be a number from 0 to 3600`,
  `loop must be a number from 1 to 3600`,
  `a cue must start before the loop ends and finish fading by then`,
  `fade on the scene needs loop and must end before the first cue`,
  `a cue with params needs its script`, `at most 16 tunes per look`,
  `name too long` (an effect or image name over 48 characters, a tune name
  over 32; nothing is truncated),
  `scene too large`; a cue's own malformed field gets the message the scene
  field has (`brightness must be 0..255`, ...).

**Playing a timed scene** (lamps with `timedScenes`). Activating it starts a
*run*: the lamp works out the look for the present position itself and puts
it up — colour, brightness and numeric tunes of the running effect glide over
a cue's `fade`; effect, image, mode, power and switch-type tunes cut at the
cue's time. A loop runs at `unix time mod loop` when the lamp has the time
(`GET /api/ntp` synced), otherwise from the activation, like a scene that runs
once. An effect started by the timeline gets its `time` from the timeline and
its seed from the scene and the cue; an effect that is already running is
moved to the timeline's `time` without a restart. When that would move a
script effect's `time` back by more than a second (a loop's wrap, or a scene
started on a script that has been playing), the script begins again — fresh
state, the look's seed and tunes — because its state may hold earlier times.
It begins again only while the lamp is lit: during a fade-out it is only
moved to the earlier `time`, and a dark lamp starts it at the timeline's
`time` when switched on. A hardcoded effect carries on from the earlier `time`
(what that shows depends on the effect: the fire family looks as if no time
had passed, a carousel goes back to an earlier slot). A cue naming an effect
or image the lamp does not have is skipped; the rest of it still applies.
The start look's own effect or image must be on the lamp: if it is not,
activation answers `404` (`no such script` / `no such image`) exactly like a
plain scene and starts nothing — no run, nothing saved, the current scene
unchanged.

- While it runs, `GET /api/state` reports
  `"timeline": {"pos": <s, to the millisecond>, "len": <s>, "loop": bool, "waiting": bool}`
  (`len` is the loop length, or the end of the last cue's fade) and keeps
  `scene` at the scene's name whatever the cues switch to; `timeline` is
  `null` otherwise. `waiting` stays true until the start look is up: an
  answer with `"waiting": false` shows the run's look, never the one before.
- Nothing a run does is saved or sent to the swarm; MQTT state is published
  at cuts and when a glide ends. The start look is saved once at the start,
  and the look the lamp shows is saved once when the run ends.
- A scene that runs once stops at its end and stays the current scene.
- A run ends when any scene is activated (the same one starts again), when
  the scene is saved or deleted, on entering stream mode, and on
  any manual change of effect, image, mode, colour, brightness or a tune
  (HTTP, BLE, MQTT, buttons, a swarm peer's state). The lamp keeps the look
  it had, the change goes on top, and `scene` becomes `null`.
- Power does not end a run: switched off, the timeline keeps moving and
  nothing lights up; switched on, the lamp shows the look for the present
  position. A scene that sets `on` itself (in the start look or a cue) is
  ended by a manual power change.
- **In a swarm** starting a timed scene on one member starts every member's
  own timed scene of that name at the same moment (without `startAt` the
  origin picks now + 500 ms); a power change on any member switches all of
  them and the runs go on, any other manual change ends the run on every
  member, and a member without a scene of that name is left alone (see
  [Extension packets](#extension-packets--plsw-v2-270), kind 3). A timed
  start made on one member within about 0.3 s of a run ended by hand on
  another member — also by saving or deleting the running scene there — can
  be ended again on the starting member by that other member's first state
  snapshot; start it again. A client that saves a scene to several members
  and then starts it waits about 600 ms after the last save.
- **Reboot and power cut.** While a run plays the lamp keeps one record in
  NVS — the scene's name and the brightness cap it was started with —
  written once at the start and erased once when the run ends (no
  positions). After a restart a loop plays on from position 0 on the lamp's
  own timer and moves to the clock position as soon as the lamp has the
  time; a lamp without time sync stays on its timer. A scene
  that runs once does not start again: the lamp puts up its final look,
  saves it and keeps the scene current. A run that was still waiting for
  its `startAt` leaves no record and starts nothing. Nothing is resumed
  after a crash, a watchdog or a brown-out reset, nor in a safe boot: the
  record is dropped and the lamp keeps what it restored at boot.
- **Brightness limits.** The lamp's own limits (`/api/limits`) apply as
  always. A run started with an AI key that has a brightness cap
  (`maxBrightness`) never sets a brightness above that cap — not at a cue,
  not in a glide, not in the look it saves, and not after a restart.

`GET /api/debug/writes` (admin, lamps with `timedScenes`) answers
`{"nvs": <count>, "files": <count>, "effectLag": <ms>|null}`: NVS and file
writes since boot, for tests that check a run writes nothing; and, while a
timed scene has an effect up, how many ms that effect's own clock is behind
the one the timeline gave it (`null` otherwise). An effect takes its clock
from the moment the timeline asks, not from when it has loaded, so this
stays within the effect clock's 10 ms tick.

#### Starting a scene (`startAt`, `on`)

`POST /api/scenes/<name>/activate` takes an optional JSON body
`{"startAt": <unix time in ms>, "on": true}`; both fields are optional and
work for plain and timed scenes. Without a body the scene starts at once.

- `startAt` ahead: the lamp keeps its present look until then and reports
  `"timeline": {"pos": 0, ..., "waiting": true}` (a plain scene reports
  `len` 0), then starts — a plain scene is then activated exactly as without
  a body. A manual change while it waits cancels the start (power does not,
  unless the scene sets `on`). More than 60 s ahead is refused (checked when
  the lamp has the time).
- `startAt` behind: a timed scene enters at the position that follows from
  it, without showing its start look first; past the end of a scene that
  runs once it shows (and saves) the final look. A plain scene applies at
  once.
- Positions: a scene that runs once is at `now - startAt` (or `now -` the
  request when there is no `startAt`); a loop is at `unix time mod loop` and
  needs no `startAt` (it still waits for one that is ahead). A loop started
  without the time moves to the clock position when the clock arrives.
- Without the time (`GET /api/ntp` not synced, or a lamp without
  `timedScenes`) `startAt` is ignored and the scene starts at once.
- `"on": true` switches the lamp on at the start, once the look is in place;
  the switch is saved and published to MQTT but not sent to the swarm on its
  own. It is ignored when the scene sets `on` itself.

The answer is `{"status":"ok","scene":"<name>","timed":true|false,
"clock":true|false,"power":"scene"|"on"|"kept"}`: `timed` — a timed run was
started; `clock` — the lamp had the time (false: it started on arrival);
`power` — `scene` the scene sets power itself, `on` switched on because the
body asked, `kept` left as it was. A client that gets no `power` field
(older firmware) sends power itself. A bad body is `400` with exactly one of
`body must be a JSON object`, `startAt must be a time in milliseconds`,
`startAt is more than a minute ahead`, `on must be true or false`, and
nothing is applied.

Activation of a plain scene applies the fields in the order the lamp needs
— content (script/image/mode), params, brightness, power (only when the
scene sets `on`), then colour — through the same paths as manual control, so
it persists and mirrors to MQTT and the swarm exactly as if the user had
clicked through it. A timed scene does not: its run saves only what
[Playing a timed scene](#scenes-apiscenes) lists, publishes MQTT at cuts and
when a glide ends, and reaches the swarm only as kind 1 and kind 3 (see
[Extension packets](#extension-packets--plsw-v2-270)), never as a state
snapshot. Names are 1–32 of `A-Z a-z 0-9 _ -`.

**Current scene (2.7.0).** After an activation, `GET /api/state` reports
`"scene": "<name>"` for as long as the lamp still shows what the scene put up:
the same mode and, in `js`/`frame` mode, the same effect/image. Colour,
brightness and tune changes don't end it (clients show them as drift from the
scene); switching effect or image does, and so does any explicit mode pick
(`POST /api/mode`, BLE, MQTT), even to the mode the lamp is already in — then
`scene` becomes `null`. It
survives a reboot and is cleared when the scene is deleted. In a swarm the
activation is announced to the peers, which activate their own scene of the
same name (see [Extension packets](#extension-packets--plsw-v2-270)).

### Draw mode (`/api/frame`)

`frame` is a fourth value for `mode` (alongside `stream`, `api`, `js`):
a single still image, uploaded by a client and remembered by the lamp.
Enter it with the existing `POST /api/mode {"mode":"frame"}` — no
separate endpoint. It is persisted like the other modes (survives
reboot; the stored frame is repainted on power-on) and is suspended for
the duration of any live WebSocket stream, resuming the moment the
stream closes. Entering `frame` mode stops the local JS player.

`baseColor` behaves exactly as it does in `js` mode: `POST /api/color`
— body `{colors:[[r,g,b], …]}` in every case, a single-entry array
(`{colors:[[r,g,b]]}`) for a "solid color" update — updates and persists
`baseColor` from the first entry, and it is returned by
`GET /api/base_color` / `GET /api/state`, but it does **not** repaint the
panel — the drawn frame stays on screen.

| Method | Path | Body / Returns |
|---|---|---|
| POST | `/api/frame` | Raw `application/octet-stream` body, **exactly** `logicalW * logicalH * 3` bytes — row-major RGB over the **logical** grid (pixel-group tiling, rotation, and serpentine wiring are applied by the firmware, not the client). Requires **creator** role or above. |
| GET  | `/api/frame` | `application/octet-stream` — the stored frame in the same raw layout, with `X-Frame-W` / `X-Frame-H` response headers giving its width/height. Requires **user** role or above. |
| DELETE | `/api/frame` | Erases the stored frame; `{"status":"ok"}`, also when there is none. A lamp that shows it (frame mode, on) goes back to its colour; saved images are kept. Requires **creator** role or above. |

`POST /api/frame`:
- Wrong body length → `400` with
  `{"status":"error","message":"expected N bytes (WxHx3)"}`, where `N`,
  `W`, `H` reflect the lamp's current logical grid. The frame is not
  saved.
- Correct length → saved to flash. Returns `{"status":"ok","w":W,"h":H}`.
  The panel repaints immediately **only if** the lamp is already in
  `frame` mode, powered on, and not currently receiving a WebSocket
  stream; otherwise the save is silent until the lamp next enters/resumes
  `frame` mode.

`GET /api/frame`:
- No frame has ever been saved, **or** the stored geometry doesn't match
  the lamp's current logical grid (e.g. pixel grouping changed since the
  frame was drawn) → `404` with
  `{"status":"error","message":"no frame stored"}`. A geometry mismatch
  is treated identically to "nothing stored" — the lamp never paints a
  frame at the wrong size.
- Otherwise → `200` with the raw bytes and the `X-Frame-W`/`X-Frame-H`
  headers.

**On-flash format.** The lamp keeps at most one frame, at
`/storage/frame.bin`: 4-byte magic `"PLFR"`, then width and height as
**u16 little-endian**, then the raw row-major RGB payload
(`width * height * 3` bytes, no padding). The loader rejects the file
(same as "not found") if the magic doesn't match or the stored
width/height differ from the lamp's current logical grid.

**Wormhole lamps.** Unlike streamed or `js` content, frame mode paints the
logical grid directly on wormhole-form lamps — there is no per-ring
mirror-tiling step. This is a deliberate simplification; see
[`wormhole-api.md`](wormhole-api.md) for how the other render modes
differ.

**Clients.** The macOS/iOS/Android apps' **Draw** tab (creator role or
above) is the reference producer, but `/api/frame` is a normal part of
the wire contract — any client may implement its own editor against it.

### Custom forms (`/api/form`)

A lamp built from several LED parts (strips, rings, matrices) can keep a
short text that describes them. The lamp then maps its pixels onto the real
wiring, and scripts see the parts as segments. Only the `strip` firmware takes
a form; on other builds `PUT` and `DELETE /api/form` and `POST /api/form/check`
answer 409 `{"error":"forms need the strip firmware","build":"<form>"}`.
Firmware older than forms answers 404 on every `/api/form` route. The text is
at most 2048 bytes of UTF-8 text: a text holding invalid UTF-8, a NUL, a control
character other than tab, CR and LF, or DEL is refused as a whole with
400 `{"error":"invalid character","line":N}`, N the line of the first such
byte (comment lines included). A line ends at its LF; the CRs and blanks
before it belong to the line end and are dropped, so a text with CRLF line
ends reads the same as one with LF.

| Method | Path | Description |
|---|---|---|
| GET | `/api/form` | `{supported, custom, applied, name, count, text, note, icon, segments:[{kind, count, w, h, first}]}`. `icon` is the form's own icon as SVG path data on a 24 x 24 box (its `icon` lines joined with one blank), `""` without one. Without a stored form `custom` and `applied` are false and there is one segment over the render grid. User role. |
| PUT | `/api/form` | Body is the form text. Stores it and applies it. `?setCount=<n>` agrees to a new LED count; the lamp then restarts and the answer carries `restart:true`. Answers `{status, restart, segmentsEffect}`. 400 `{error, line}` for a bad text (`line` 0: about the whole text), 409 `{error:"count", current, new}` when the count differs and was not agreed, 409 `{error, build}` on other builds, 507 when the storage is full, 500 `{error:"save failed"}` when it could not be saved. Admin role. |
| DELETE | `/api/form` | Removes the stored form. Also 200 when nothing was stored. 409 `{error, build}` on other builds, 500 `{error:"save failed"}` when the form could not be deleted. Admin role. |
| POST | `/api/form/check` | Body is the form text. Parses it without storing: `{ok, name, count, note, segments}`, 400 `{error, line}`, or 409 `{error, build}` on other builds. User role. |

`GET /api` also reports `customForm` (the form is applied) and `formName`;
a client can skip `GET /api/form` when `customForm` is false or absent.
AI access keys can read `GET /api/form` but not change the form.

### Saved images (`/api/images`)

The lamp keeps a small library of saved drawings (max 30, ~1.5 KB each) on
the same SPIFFS partition, in the same binary layout as the frame store.
An image's `name` (`img-NNN`) is its id, used by scenes and every call below.
A user-chosen `label` (1–32 bytes UTF-8, no control characters) is shown in
its place; renaming changes only the label, so scenes keep working.

| Method | Path | Description |
|---|---|---|
| GET | `/api/images` | `{"status":"ok","images":[{"name":"img-001","w":16,"h":8,"label":"Heart"}],"count":1,"max":30}` — `label` only when set. User role. |
| POST | `/api/images` | Snapshot the currently stored frame into the lowest free slot; optional body `{"label":"Heart"}`. Returns `{"status":"ok","name":"img-001"}`. 400 `bad label`, 404 `no frame stored`, 409 `image store full`. Creator role. |
| POST | `/api/images/{name}/label` | Rename: `{"label":"Heart"}`; an empty or `null` label clears it. 400 `bad label`, 404 `no such image`. Creator role. |
| GET | `/api/images/{name}` | Raw RGB octet-stream + `X-Frame-W`/`X-Frame-H` headers — same shape as `GET /api/frame`. User role. |
| POST | `/api/images/{name}/show` | Copy the image into the frame store, display it, persist mode `frame`. 400 `geometry mismatch` if it was drawn on a different grid. Creator role. |
| DELETE | `/api/images/{name}` | Remove the image. Creator role. |

Saved images survive reboots and OTA but are wiped by a full factory reset.
The built-in `carousel` effect (see `/api/js`) cycles through them.

### Updates & reset

| Method | Path | Body |
|---|---|---|
| POST | `/api/ota`          | `application/octet-stream` firmware image. |
| GET  | `/api/ota/info`     | `{version, date, time, partition, idf, form, target}` |
| POST | `/api/reset`        | `{scope: "wifi" \| "full"}` |

### Swarm provisioning (`/api/swarm*`)

Admin role. These endpoints provision and monitor a lamp's **swarm**
membership — the lamp-to-lamp ESP-NOW propagation described in full under
[Swarm mode](#swarm-mode-esp-now-plsw-v1) below. `id` is 16 hex
characters (8 raw bytes); `key` is 64 hex characters (32 raw bytes, the
HMAC-SHA256 key); `channel` is a WiFi channel number (1–14) or `0` for
"unset/use whatever channel the radio is already on."

| Method | Path | Body / Returns |
|---|---|---|
| GET  | `/api/swarm`        | `{"member":bool,"id":"<16hex or empty>","enabled":bool,"channel":N}` — the key is **never** returned. |
| POST | `/api/swarm`        | `{"id":"<16hex>","key":"<64hex>","channel":N}` → join (implies enable). `200 {"status":"ok"}`; `400 {"status":"error","message":"invalid id/key/channel"}` on malformed input. `409` when the lamp has no WiFi (STA) connection and `channel` is 0/absent — an AP-less lamp can't pin the swarm channel; send an explicit `channel` to join anyway. |
| DELETE | `/api/swarm`      | Leave: erases the swarm identity (`sw_id`, `sw_key`) and disables (`sw_on`). Always `200 {"status":"ok"}`, even when already not a member. |
| POST | `/api/swarm/enable` | `{"enabled":bool}` — toggle participation without losing membership. `200 {"status":"ok"}`; `400 {"status":"error","message":"not a swarm member"}` when enabling a non-member (disabling a non-member is a harmless no-op, `200`). |
| GET  | `/api/swarm/stats`  | `{"tx":n,"rx":n,"txFail":n,"lastFrom":"aa:bb:cc:dd:ee:ff","lastRssi":n,"dropAuth":n,"dropReplay":n,"relayed":n,"applied":n,"stackFree":n}` — link-layer counters (`tx`/`rx`/`txFail`/`lastFrom`, and `lastRssi`: how strongly that last frame arrived, in dBm; below about -85 a link loses frames) plus protocol-layer counters (`dropAuth`/`dropReplay`/`relayed`/`applied`), plus `stackFree`: the swarm worker task's FreeRTOS stack high-water mark in bytes (0 if the worker isn't running). |
| POST | `/api/swarm/ping`   | Debug only: broadcasts a 32-byte plaintext test packet (`"PLSW-SPIKE"` + sender MAC + sequence, zero-padded) and bumps `tx`. Not part of the authenticated protocol below. With a body `{"deaf":ms}` it sends nothing: the lamp then hears nothing from its swarm for that long (at most 10000; `0` ends it) and answers `{"deaf":ms}` — for tests of a member that missed a change. |

### Config pages (HTML)

The lamp also serves HTML pages for direct browser use: `/`, `/control`,
`/compose`, `/stream`, `/js`, `/config`, `/network`, `/mqtt`, `/ntp`, `/ota`.
These are convenience UIs, not part of the protocol contract.

## WebSocket streaming (`/ws`)

Connect to `ws://<host>/ws` (or `wss://` if you add a reverse proxy).
For paired lamps, the token goes in the URL: `ws://<host>/ws?token=<…>`.

Binary protocol — each frame is one command:

| Byte(s) | Description |
|---|---|
| `0`     | Command. `0x01` color frame · `0x02` power · `0x03` clear. |
| `1..2`  | (`0x01` only) LED count, big-endian uint16. |
| `3..`   | (`0x01` only) RGB data, 3 bytes per LED. |

Power command: `[0x02, 0x00]` = off · `[0x02, 0x01]` = on.
Clear command: `[0x03]` (no payload).

LEDs auto-enable on the first color frame (no flicker on connect).

**Wormhole lamps** route streamed frames through a per-ring expand step;
see [`wormhole-api.md`](wormhole-api.md) for the frame-size contract and the close
codes the server uses on mode changes.

## BLE GATT

Used primarily for onboarding (no WiFi yet) and low-power control.

All characteristics live under the vendor service
`4d9b71c0-1f8e-4a1f-9b8c-3d2e1a0e5c00`; each characteristic's 128-bit UUID is
that base with the last byte replaced by the **suffix** below (e.g.
`device_info` = `…5c01`). Access: **R** read · **W** write · **N** notify.
(Source of truth: `main/bt_service.c` `DEF_UUID(...)` and the characteristic
table — keep this in sync with it.)

| Characteristic | Suffix | Access | Purpose |
|---|---|---|---|
| `device_info`    | `01` | R     | JSON shape matching `GET /api`, except the stable id key is `id` here (and over mDNS) rather than the HTTP response's `deviceId`. |
| `wifi_scan`      | `02` | R W N | Write to start a WiFi scan; read/notify the result list. |
| `wifi_config`    | `03` | W     | SoftAP onboarding — set home SSID + password. |
| `wifi_status`    | `04` | R N   | WiFi connection status. |
| `power`          | `05` | R W   | Single byte on/off. |
| `color`          | `06` | R W   | `r g b` (3 bytes). |
| `mode`           | `07` | R W   | One of `api` · `js` · `stream` · `frame`. |
| `current_script` | `08` | R W N | Current script name (read encrypted when paired). |
| `play_next`      | `09` | W     | Advance to the next script. |
| `play_prev`      | `0a` | W     | Back to the previous script. |
| `upload_meta`    | `0b` | W     | Chunked script upload — metadata. |
| `upload_data`    | `0c` | W     | Chunked script upload — data chunks. |
| `upload_status`  | `0d` | R N   | Script-upload progress / status. |
| `pair_token`     | `0e` | R     | Hand the HTTP bearer token to a bonded peer (read encrypted). |
| `pair_claim`     | `0f` | W     | Claim the lamp / mint a token (write encrypted). |
| `pair_unpair`    | `10` | W     | Unpair (write encrypted). |
| `brightness`     | `11` | R W   | Brightness (byte). |
| `script_params`  | `12` | R W   | Script knobs / switches. |
| `fps`            | `13` | R     | Current render FPS. |
| `fetch_meta`     | `14` | R W   | Download a stored script — metadata. |
| `fetch_data`     | `15` | R     | Download a stored script — data. |
| `script_delete`  | `16` | W     | Delete a stored script. |
| `script_stop`    | `17` | W     | Stop the current script. |
| `device_name`    | `18` | W     | Set the node name. |
| `form_set`       | `19` | W     | Set the lamp form. |
| `ota_meta`       | `1a` | W     | OTA firmware upload — metadata. |
| `ota_data`       | `1b` | W     | OTA firmware upload — data chunks. |
| `ota_status`     | `1c` | R N   | OTA progress / status. |
| `factory_reset`  | `1d` | W     | Factory reset. |

Paired lamps require an encrypted/bonded link for every write
(`BLE_GATT_CHR_F_WRITE_ENC`) and for the sensitive reads `current_script` and
`pair_token` (`READ_ENC`); `pair_claim` / `pair_unpair` always require an
encrypted write. Just-Works pairing is supported today; a passkey upgrade is
on the roadmap.

[`ble-share.md`](ble-share.md) documents a separate **client-to-client** BLE flow
for handing share keys between phones — that one does not touch the
firmware at all.

## Swarm mode (ESP-NOW, PLSW v1 + v2)

This documents PlaiiinLightOS's lamp-to-lamp broadcast protocol byte for
byte, so a third-party firmware or bridge can join a swarm without access
to this repository. It is **not** a client-to-lamp transport — lamps
speak it to each other over raw ESP-NOW broadcast
(`FF:FF:FF:FF:FF:FF`), riding whatever WiFi channel the sender is on
(the AP's channel while associated; the swarm's stored channel while
AP-less). Clients provision swarms and read status over the ordinary
HTTP surface — see [Swarm provisioning](#swarm-provisioning-apiswarm)
above.

### Packet format — "PLSW" v1

Raw ESP-NOW broadcast payload, little-endian multi-byte fields, ≤250
bytes total:

| Offset | Size | Field | Notes |
|---|---|---|---|
| 0 | 4 | magic | ASCII `PLSW` |
| 4 | 1 | version | `1` |
| 5 | 8 | swarm id | Raw bytes of the 16-hex swarm id (decoded, not ASCII hex) |
| 13 | 6 | origin | Origin lamp's STA MAC address |
| 19 | 4 | seq | u32 LE, strictly increasing per origin |
| 23 | 1 | hop | `0` = original broadcast, `1` = relayed once |
| 24 | 1 | on | `0`\|`1` |
| 25 | 3 | color | `r, g, b`, one byte each |
| 28 | 1 | brightness | `0`–`255` |
| 29 | 1 | mode | `0` = `api`, `1` = `js`, `2` = no-change (origin is in `frame`/`stream`/any other mode — receivers apply on/color/brightness only and skip mode+effect) |
| 30 | 1 | effect name length (L) | `0`–`32` |
| 31 | L | effect name | ASCII, no NUL terminator |
| 31+L | 16 | HMAC | HMAC-SHA256 over bytes `[0, 31+L)`, keyed with the 32-byte swarm key, truncated to the first 16 bytes |

**HMAC coverage includes the hop byte.** Offset 23 (`hop`) is inside the
signed region, so a relaying lamp that flips `hop` from `0` to `1` must
**recompute** the tag over the mutated bytes with the shared swarm key
before re-broadcasting — the original origin's tag no longer validates
once `hop` changes. A receiver verifies against whichever tag arrived
with the packet, using a constant-time comparison of the 16-byte
truncated HMAC.

### Semantics

- **Snapshot, not delta.** Every packet is the origin's complete current
  state at broadcast time.
- **Apply rules:** receivers always apply on/off, brightness, and color
  (color updates `baseColor`, per the `js`/`frame` blend contract already
  documented above). Mode is applied only when it's `api` (0) or `js`
  (1); mode `2` means "skip mode and effect, apply the rest." When mode
  is `js` and the receiver has a saved script matching the effect name,
  it plays it; otherwise the receiver keeps its current effect/mode (the
  "color fallback") and still applies on/color/brightness. A power-off
  packet never restarts a stopped effect; a receiver already playing the
  named script is not restarted.
- **Coalescing:** an origin coalesces local changes and broadcasts at
  most once per ~100 ms (≤10 Hz) rather than one packet per change.
- **Changes at the same moment:** snapshots of two members that were changed
  within ~0.1 s of each other cross on the air. A snapshot that arrives within
  100 ms (a relayed one: 350 ms) of another member's change, or of the
  receiver's own, crossed it. Then, for each of effect/mode, color, brightness
  and on/off: the change made on the lamp with the higher MAC address counts,
  and a value that is only the one from before the other change doesn't count
  at all. A lamp whose own change crossed another sends its state once more
  afterwards. Until firmware 2.9.0 the two lamps swapped their states instead.
  A lamp also keeps a part that was changed on it and that it has not sent yet
  when a snapshot arrives whose value for that part is the one the swarm had
  already: its sender changed something else. Two scenes started at the same
  moment (kinds 1 and 3) are settled like the parts; the lamp whose scene
  counts sends it once more, and a scene that doesn't count is not started.
  The first snapshot that follows such a scene's kind 1 within a second and
  three sequence numbers holds the look of that scene; members pass it on but
  don't apply it. A lamp that gives up its own scene for a member's sends no
  snapshot for it.
- **Replay/de-dupe:** a receiver tracks the last-seen `seq` per origin
  MAC (up to 16 origins, LRU-evicted) and accepts a packet only if `seq`
  is strictly greater than the last one accepted from that origin; an
  unrecognized origin is accepted and inserted. `seq` is persisted to NVS
  every 64 increments and restored as `persisted + 64` at boot, so a
  rebooted origin never reuses a sequence number a peer has already
  accepted.
- **Relay-once flooding:** a lamp that accepts a `hop == 0` packet
  re-broadcasts it once with `hop = 1` (and a recomputed tag, see above)
  after a random 10–49 ms jitter; `hop == 1` packets are never relayed
  further. A lamp ignores packets whose origin MAC is its own.
- **Auth failure / wrong swarm:** a packet whose magic, version, swarm
  id, or HMAC doesn't match is dropped silently and counted (`dropAuth`
  in `/api/swarm/stats`); a packet that fails the replay check is counted
  separately (`dropReplay`).
- **Channel:** an associated lamp's ESP-NOW rides its AP's WiFi channel
  automatically. An AP-less lamp pins its radio to the `channel` value
  stored at join time. This path ships **unverified on hardware** — both
  bench lamps used for verification stayed associated to the same home
  AP.
- **Delivery:** ESP-NOW broadcast has no ack/retry, and a lamp misses some
  frames (3 to 9 % measured between two lamps in one room, at times more and
  several in a row). A lamp therefore sends every packet it originates more
  than once, as the same bytes with the same `seq`: at once and again 30 ms
  later, before any newer packet; and the last packet it sent three more
  times, 150, 300 and 600 ms apart (about 1.1 s in all; frames are lost
  together over a few hundred ms), unless it has sent something newer or
  taken a packet from a peer in the meantime (a late copy must not put an
  old state over a newer one). A receiver applies and relays the first copy it gets and drops the
  others at de-dupe, as older firmware does too. A relay is sent once. A
  change still missed heals with the next state packet of any member
  (kind 4, below); among lamps up to 2.9.0, with the origin's next
  snapshot.
- **Multi-hop caveat:** relay-once flooding is implemented and shipped,
  but hardware verification so far covers only a 2-lamp bench (single
  hop, no relay traversal actually exercised).
- **Off lamps follow the effect (2.7.0):** a `js` packet from an off origin
  carries its *selected* effect (what power-on starts), and an off
  receiver selects it without switching on. Before 2.7.0 an off origin sent
  no effect name and an off receiver ignored it.

### Extension packets — "PLSW" v2 (2.7.0)

Sent **next to** the v1 snapshot, never instead of it, so a v1-only lamp
keeps mirroring the plain state: it drops version-2 packets at its version
check, silently and before any crypto. Same first 24 bytes as v1 (with
`version = 2`) and the same per-origin `seq` counter, de-dupe, relay-once
and HMAC rules.

| Offset | Size | Field | Notes |
|---|---|---|---|
| 0 | 24 | header | magic, version `2`, swarm id, origin, seq, hop — as v1 |
| 24 | 1 | kind | `1` = scene activated, `2` = tunes, `3` = timed scene started, `4` = state (after 2.9.0) |
| 25 | 1 | name length (L) | `1`–`32`; in kind 1, `0` = "the scene ended"; in kind 4, `0` = no effect |
| 26 | L | name | scene name (kinds 1 and 3) or effect name (kinds 2 and 4), ASCII, no NUL |
| 26+L | … | body | kind 1: none. Kind 2: `count` (1 byte), then `count` × [`len` (1 byte, 1–32), param name, value as float32 LE], then (after 2.9.0) how many tune changes the sender knows of (u32 LE) and flags (1 byte; bit 0 = no change, sent again for a member that is behind). Kind 3: start time (8 bytes, unix ms, u64 LE; `0` = none), then flags (1 byte; bit 0 = switch on). Kind 4: on, r, g, b, brightness, mode (6 bytes, as v1 bytes 24–29), changed (1 byte: bit 0 effect/mode, 1 colour, 2 brightness, 3 on/off, 4 this is a scene's look; bit 7 = nothing changed, the sender only tells what it knows), then 4 × u32 LE: how many changes of effect/mode, colour, brightness and on/off the sender knows of, then the scene start its scene comes from: its count (u32 LE) and the MAC of the lamp that made it (6 bytes), then the scene name's length S (1 byte, 0–32; `0` = no scene) and the name, then the run that scene is if it is a timed one: start time (8 bytes, as kind 3) and flags (1 byte; bit 0 = switch on, bit 1 = a run from that start; all 9 bytes `0` when it is none), then how many tune changes the sender knows of (u32 LE, as in kind 2) |
| end | 16 | HMAC | over everything before it, as v1 |

- **Scene (kind 1):** sent when a scene is activated. A receiver that has a
  scene of that name activates its **own** copy, so its tunes and image come
  along and its `/api/state` reports the scene. A receiver without one
  ignores it; the v1 snapshot still mirrors the state. The scene packet goes
  out before the coalesced v1 snapshot. An empty name is sent when the
  origin's scene ends by an explicit mode pick, and receivers end theirs.
- **Tunes (kind 2):** sent ~150 ms after an effect's tunes change (coalescing
  a knob drag), carrying the effect's **current** values, not just the
  changed one; a long list is split over several packets. A receiver applies
  them to its copy of the effect (stored, and live if it's playing it) and
  ignores an effect it doesn't have. After 2.9.0 every packet also carries
  the sender's tune count (see kind 4), and a member that missed a change
  gets the tunes again.
- **State (kind 4, firmware after 2.9.0):** the v1 snapshot with what a snapshot cannot
  say: which parts its sender changed, and how many changes of each part it
  knows of (a count per part, kept by every member from 0 when it joins the
  swarm or starts, and raised by one with every change it makes or follows).
  Every state announcement is a kind 4 and then the v1 snapshot, for members
  up to 2.9.0; the snapshot has the lower `seq` of the two although it
  goes out second, so a member that took the kind 4 drops it at de-dupe (it
  still relays it once, for older members). A member never applies a
  snapshot from an origin it has heard kind 4 from, unless three come in a
  row without one (that origin is on older firmware now). A receiver takes a
  part its sender changed as a change (the rules of *Changes at the same
  moment* apply). A part its sender did not change is only what the sender
  knows: taken when the sender's count is higher than the receiver's; kept
  when it is lower, and the receiver then sends a kind 4 with bit 7 set
  0.15–0.45 s later (at most one a second, not while a scene start is
  under way), which changes nothing on a member that knows as much and
  brings one that is behind up to date. Equal counts of 0: the sender's
  value is taken (as up to 2.9.0, a new swarm takes the state of the lamp
  changed first); equal counts above 0 and different values: the lamp with
  the higher MAC address keeps its own. So a member that missed a change no
  longer puts the old value back on the others when something else is
  changed on it: only what was changed spreads, and it takes the rest from
  the swarm. Parts set by a scene that a member's scene replaced within a
  second are taken from that member's next kind 4 whatever the counts.
  Up to 2.9.0 every snapshot was the sender's whole state, and a member
  that had missed "on" switched the swarm off again when a scene was started
  on it.
  A member that missed every copy of a change catches up without one: a
  lamp that has neither sent nor heard a kind 4 for 10–15 s (random within
  that) sends one with bit 7. Every member hears it and puts off its own, so
  a swarm sends about one such packet every 10–15 s; members that agree
  change nothing, one that knows less takes from it, one that knows more
  answers. A lamp that has just started knows of no changes, so it takes the
  swarm's look then. Up to 2.9.0 a member that was behind stayed so until
  the next change.
  Tunes have a count of their own, carried in kind 2 and kind 4; their
  values travel in kind 2 only. A member whose kind 4 has a lower count than
  ours, for the effect both play, is sent its tunes again (kind 2 with flag
  bit 0, which raises its count and is no change); one with a higher count
  is asked with a kind 4 with bit 7. Not during a timed run: a kind 2 ends a
  member's run. Up to 2.9.0 a member that missed a tune change kept the old
  values until the next one.
  Two tune changes of one effect from two lamps that arrive within 0.1 s of
  each other (0.35 s when relayed) were made at the same moment: every
  member keeps the one from the higher MAC address, and that lamp sends its
  tunes once more (flag bit 0) when it hears the other's. Up to 2.9.0 each
  lamp took the other's, and the two ended swapped.
  Kind 4 also settles which of two scene starts counts. Every member knows
  the start its scene comes from, as a count of the scene starts the lamp
  that made it knew of, plus one, and that lamp's MAC address (from 0 when it
  joins or starts). The start with the higher count is the later one, made
  knowing of the other; with equal counts they were made at the same moment
  and the one from the higher MAC address counts. A member that hears of a
  later start than its own follows it (activates its copy and takes the look
  of the kind 4; a timed copy starts its run from the start time the kind 4
  names); one that knows a later one keeps it, takes only what the
  sender changed since, and tells the sender as above. A plain scene start
  is kind 1 with its kind 4 about 30 ms behind it, a timed one kind 1, kind
  3 and its kind 4 about 30 ms behind that; a member that has heard kind 4
  from the origin holds the kind 1 and kind 3 until then. If nothing comes
  within 0.3 s, the member does not take them either: it sends a kind 4 with
  bit 7, and a member that knows a later start answers in the same way (one
  in a timed run, too: its kind 4 names the run, which the member joins).
  Arrival times used to decide, and with three lamps one now and then ended
  on another scene or without the scene's name: a start made after following
  another member's arrived late through a relay and was taken for a
  crossing, a lost kind 1 left the look without its name, and a look was
  taken apart from its scene. Timed starts were still decided that way in
  the first firmware with kind 4.
  A part changed on a member after its own start is later than both of two
  starts made at the same moment. If the other start counts, the member
  follows that scene but leaves such a part alone, and announces it as a
  change on top of the scene (one more in its count); members in that scene
  take it, however soon after the scene it arrives. An effect chosen that way
  ends the scene, as always. Not over a timed scene, whose run a change would
  end on every member: that scene replaces the change. Before this rule a
  plain scene could replace it too.
- **Timed scene started (kind 3, lamps with `timedScenes`):** a lamp that
  starts a [timed scene](#scenes-apiscenes) sends kind 1 with its name (a
  member on older firmware activates its own copy's start look from that,
  and ignores kind 3) and then kind 3 — and **no** v1 snapshot of the
  start. Firmware after 2.9.0 sends a kind 4 about 30 ms behind kind 3
  (above), and the copies of kind 3 below each have it behind them. A snapshot or tunes still waiting to go out from a change made just
  before the start (a brightness set, then the scene within 100 ms) are sent
  first, so they cannot end the members' new runs. Kind 3
  goes out, like every packet (see *Delivery* above), up to five times with
  the **same** `seq`: ~30 ms after kind 1's second copy, again 30 ms later,
  then 150, 300 and 600 ms apart (a lost kind 3 is not healed by any later
  packet); a member that got one drops the others at the replay check, so
  nothing starts or is relayed twice. The three late copies stop once the
  origin sends any other packet or takes one from a peer. If the
  activation had no `startAt` and the lamp has the time, it starts the run
  itself at now + 500 ms and sends that time, so the members can meet it;
  a lamp without the time starts at once and sends `0`. Flag bit 0 is the
  activation's `"on": true`; that power request travels only in kind 3, so a
  member on older firmware, or one built without the player, that was off
  stays off (it activates its copy from kind 1 without it). A member with
  the player ignores kind 1 when its own scene of that name is timed; on
  kind 3 it starts its **own** timed scene of that name at that start time,
  with that power request and no brightness cap (a member without the
  time, or start time `0`: on arrival). A member that has no scene of that
  name, or a plain one, does nothing on kind 3. A scene whose start look is
  missing on the origin is refused there (`404`) and nothing is sent. Lamps
  built without the player send and handle no kind 3, and honour kind 1 as
  before, also for a timed document.
- **While a timed scene runs or waits:** the timeline sends nothing, and a
  run that ends by itself sends nothing. A v1 snapshot that arrives then is
  a change made by hand on a member: if its `on` differs from the lamp's,
  the lamp applies the power alone and the run goes on (a run whose scene
  sets power is ended by it, as by a local power change); otherwise it is
  applied as always, which ends the run. Plain scenes are sent as before:
  kind 1, then the snapshot.
- **A run that ends by a change sends its snapshot three times.** When a
  timed run (playing or waiting) ends on a member by anything other than
  reaching its end or another timed start — a manual change, a plain scene,
  saving or deleting the scene — that member sends a v1 snapshot at once
  (with the change's own snapshot when the change makes one; a save or
  delete makes none) and twice more, ~200 ms apart, each a new packet (new
  `seq`, current state). A member still in its run takes the first it gets
  as a power change when the power differs (it keeps running) and a later
  one, with the same power now, as a change of the look, so it ends its run
  and takes the look: any two of the three do. When the power does not
  differ, any one does; for every other member the repeats change nothing.
  A timed start made on that member, or a kind 1 or kind 3 heard from a
  peer, cancels what is still to go of it (a snapshot only the end asked
  for, and the repeats): the swarm has moved on to a new start, and a late
  repeat would end the new run or wait on a member. An origin sends kind 1
  and kind 3 at once, not at the worker's next turn, to keep that window
  short. A member that ends its run because of a received packet sends
  nothing.
- **No echo:** applying a received packet never broadcasts one of its own.

## Form factors & geometry

A lamp's `lampForm` field is one of `tower`, `display`, `wormhole`,
`strip`, `cube`, `rocket` (and a small open set of others). The lamp's
*model* is `modelName + modelVersion` (`tower8` + `v2` = `tower8v2`), which is
what clients display; a profile's filename is exactly that model. The model
is *not* the lamp's name: a freshly burned lamp boots as
`<nodeName>-<MAC suffix>` (`tower8-3FA8`, the same suffix as its provisioning
AP) so several lamps of one model stay distinguishable, and the owner can
rename it freely afterwards. A full factory reset restores the name from
`modelName`. Lamps that only OTA onto this firmware keep their existing name
and seed `modelName` from it with an empty `modelVersion`; older firmware
omits both keys, in which case clients fall back to `lampForm`. For matrix lamps,
`logicalW/H` and `physicalW/H` may differ when pixel grouping is set —
clients build frames at the **logical** size, the firmware tiles each
logical pixel onto a `pixelGroupW × pixelGroupH` block of physical LEDs.

Wormholes are special: render geometry and physical geometry differ by
construction. See [`wormhole-api.md`](wormhole-api.md).

## Errors

The HTTP API uses standard status codes:

- `400` — bad request body.
- `401` — missing / invalid token (paired mode).
- `403` — token valid but role insufficient ([`sharing-api.md`](sharing-api.md)).
- `404` — endpoint not applicable for this lamp form.
- `409` — request conflicts with current state (e.g. mirror mode on a
  non-wormhole, OTA in progress).
- `5xx` — firmware error; usually transient.

WebSocket close codes follow RFC 6455 (1000 normal) plus
application-specific codes documented in [`wormhole-api.md`](wormhole-api.md).

## Versioning

`GET /api` returns `apiVersion`. Its current value is `api.version` in
[`version.properties`](../version.properties) (also advertised as the mDNS
`api` TXT record); it is bumped whenever the wire contract gains something.
The contract is additive within a major version — new fields may appear, existing ones
will not change meaning. A breaking change increments the major component.

## Reference implementation

The firmware in this repository implements every endpoint described above
— start in `main/` and follow the route registrations there. The shared
`shade()` runtime that powers JS scripts is in `portal/shade-runtime.js`
(reference emulator) and `components/plbc/` (the on-device bytecode VM).
