# AOA Entry Verify ACAP

A self-contained ACAP (Axis Camera Application Platform) running directly on an Axis camera to detect tailgating at controlled entry points.

## What It Does

- Subscribes natively to AXIS Object Analytics (AOA) line crossing events via the AXEvent API
- Accepts HTTP POST badge-read events from external systems (badge readers, door controllers, ACS) via an Axis-authenticated operator route
- Maintains a FIFO queue of access tokens with configurable TTL (default 7 seconds)
- Detects tailgating: line crossing with no valid token fires an alarm
- Publishes a native Axis stateful event (`tnsaxis:CameraApplicationPlatform/aoa_entryverify/TailgatingAlarm`) that appears in the camera's event system and can drive action rules (recordings, relay outputs, PTZ, notifications)
- Hosts a web dashboard and settings UI directly on the camera

## Requirements

- **AXIS OS 12.10 or later** (the package declares `min 12.10.68`, the AXIS
  OS of the 12.10 SDK it is built with), up to AXIS OS 13.
- aarch64 (ARTPEC-8/9, CV25) or armv7hf (ARTPEC-7) camera with AXIS Object
  Analytics.

The manifest uses schema 2.x, which the ACAP Signing Service requires and
which only AXIS OS 12.10+ understands. Older firmware needs a 1.0.x build.

## Quick Start

### 1. Build

```bash
./build.sh aarch64      # -> app/AOA_Entry_Verify_1_2_0_aarch64.eap
./build.sh armv7hf      # -> app/AOA_Entry_Verify_1_2_0_armv7hf.eap
```

The build pins the SDK image (12.10.0) by digest and verifies the vendored
CivetWeb sources by sha256.

### 2. Sign

Release builds are signed with the Axis **ACAP Signing Service**
(<https://www.axis.com/support/acap-signing>, any axis.com account). The
manifest's `vendor` must be that account's e-mail address and `vendorId` the ID
the page shows; both are visible to anyone who gets the package. Keep them out
of git by putting them in `.env.signing` (git-ignored), which `build.sh` writes
into the package:

```bash
SIGN_VENDOR="you@example.com"
SIGN_VENDOR_ID="0123456789"
```

Rebuild, then upload each `.eap` to the service, which returns the signed
package. Without `.env.signing` the build keeps placeholders and cannot be
signed.

AXIS OS refuses to upgrade an app to a package with a different `vendorId`
(upload error 27). Remove a placeholder lab build before installing the signed
one, and keep signing with the same account so later versions can upgrade.

A signed package installs with **Allow unsigned applications** left off,
which is the AXIS OS 12 default. Only for lab testing an unsigned build should
you turn it on temporarily, and back off afterwards. A factory reset turns it
off; Axis plans to remove the toggle around AXIS OS 13.

### 3. Install

Set device-specific values in `.env.devices` (git-ignored) and upload the
signed package via VAPIX:

```bash
curl -k --anyauth -u "$CAMERA_USER:$CAMERA_PASS" \
  -F "packfil=@signed_AOA_Entry_Verify_1_2_0_aarch64.eap" \
  "https://$CAMERA_IP/axis-cgi/applications/upload.cgi"
```

### 4. Open Web UI

```
https://<CAMERA_IP>/local/aoa_entryverify/
```

## API

See [docs/api-reference.md](docs/api-reference.md) for full API documentation.

Key endpoints:

| Endpoint | Method | Description |
|----------|--------|-------------|
| `/local/aoa_entryverify/ingest/badge-read` | POST | Operator-authenticated badge-read ingestion endpoint |
| `/local/aoa_entryverify/admin/status` | GET | Admin-only status, event history, and alarm history |
| `/local/aoa_entryverify/admin/config` | GET/POST | Admin-only config read/write |
| `/local/aoa_entryverify/admin/threshold-crossing` | POST | Admin-only test/fallback crossing trigger |
| `/local/aoa_entryverify/admin/test` | GET | Admin-only liveness check (version) |
| `/local/aoa_entryverify/admin/test-alarm-action` | POST | Admin-only: run the configured action once |
| `/local/aoa_entryverify/admin/clear-history` | POST | Admin-only history reset |
| `/local/aoa_entryverify/admin/reset-defaults` | POST | Admin-only config reset |

## Configuration Parameters

Stored via the AXParameter API; persist across restarts and firmware upgrades.

### Detection

| Parameter | Default | Description |
|-----------|---------|-------------|
| `TokenExpirationSeconds` | `7` | Token TTL in seconds |
| `AoaScenarioId` | `1` | AOA line crossing scenario ID |
| `InputTriggerPort` | `none` | Digital input port that mints a token (device-native **0-based** index: `0` = "Port 1"), or `none` |
| `AlarmClearSeconds` | `2` | Seconds before the stateful TailgatingAlarm event auto-clears |

### Alarm Action (outbound HTTP/VAPIX on alarm)

| Parameter | Default | Description |
|-----------|---------|-------------|
| `AlarmActionType` | `none` | `none`, `virtual_input`, `a9210_output`, or `custom_http` |
| `AlarmActionTlsMode` | `verify` | Outbound TLS: `verify` (system CA), `pin` (pinned key), `noverify` (self-signed), `http` (cleartext) |
| `AlarmActionPin` | `""` | `sha256//…` pinned public key; required when `TlsMode=pin` (keep-if-blank) |
| `AlarmActionHost` | `""` | Target host for `virtual_input` / `a9210_output` (Axis device IP) |
| `AlarmActionPort` | `"1"` | Virtual input / output port number (1–65535) |
| `AlarmActionDuration` | `"5"` | Pulse duration in **seconds** (1–3600); the device times the pulse itself |
| `AlarmActionUser` | `""` | Username for auth on the action endpoint |
| `AlarmActionPass` | `""` | **Credential (masked).** See Security below. |
| `AlarmActionUrl` | `""` | Target URL for `custom_http` (`http`/`https`, no embedded credentials) |
| `AlarmActionMethod` | `GET` | HTTP method for `custom_http` (GET/POST/PUT) |
| `AlarmActionPayload` | `""` | Request body for `custom_http` |
| `AlarmActionHeader` | `""` | **Secret (masked).** Extra request header for `custom_http` (`Name: value`) |

## Security

### Transport and access control

- The API is reached only through Axis's reverse proxy (device authentication + TLS). The internal CivetWeb listener binds `127.0.0.1:8080`; there is no direct network access, and handlers are registered only at the proxy-prefixed paths.
- Two proxy roles: `/local/aoa_entryverify/admin/*` (admin) and `/local/aoa_entryverify/ingest/*` (operator).
- **Path canonicalization:** requests whose decoded path differs from their cleaned path (dot-segments, backslashes, or encoded forms of either) are rejected with `400`, so an operator cannot reach an admin handler via separator tricks.
- **CSRF / method contract:** mutating endpoints require `POST`; admin mutations additionally require `Content-Type: application/json` and `X-Requested-With: aoa_entryverify`. **Every** mutating endpoint — the operator `badge-read` included — rejects cross-site browser requests (`Sec-Fetch-Site`, or `Origin` on older browsers), so a web page can't make a logged-in browser mint tokens that would let a tailgater through. Door controllers and VMS integrations are unaffected.
- **Input validation:** every field is validated (host/URL/header/scenario/port/pin shape, control-char rejection, UTF-8, integer ranges) *before* anything is persisted — a config POST is all-or-nothing. Badge `card`/`door` values are length- and charset-checked (no log forging) and can't impersonate the camera's own trigger sources.

### Outbound alarm actions

- `AlarmActionTlsMode` controls the outbound TLS posture: `verify` (public CA), `pin` (pin the peer's key via `AlarmActionPin`, the right choice for a self-signed Axis peripheral on a bare IP), `noverify`, or `http` (cleartext, last resort). `pin` without a pin is refused, never downgraded. Redirects are never followed on a credentialed request, and the scheme is restricted to `http`/`https`.
- Digest auth is always offered; **Basic only over `verify`/`pin`**, so a man-in-the-middle on a `noverify`/`http` link can't downgrade to Basic and read the password.
- Logs show only `scheme://host` of the target — webhook paths/queries (which often *are* the secret) are never logged.
- `a9210_output` uses the device-side timed-pulse form in a single request, so the relay drops even if this app crashes or is restarted mid-pulse.

### Credential handling

- `AlarmActionPass` and `AlarmActionHeader` use the AXParameter `password` type: masked in `param.cgi?action=list` (returns `******`), in the AXIS OS 12.7+ audit log, and in the settings UI. The ACAP reads them via `ax_parameter_get` for the outbound request.
- `/admin/config` (GET) never echoes a secret's value — only `…Configured` booleans. Password, header and pin are **keep-if-blank** on save; clear with `AlarmActionClearPass` / `AlarmActionClearHeader` / `AlarmActionClearPin`.
- **Secrets are bound to their destination.** Re-pointing the action (new host or URL origin), weakening its TLS mode, or swapping the pinned key requires re-entering the password/header. (Switching to a device action drops a stored header, which device actions never use.) This covers the settings page and `/admin/config`. It does **not** cover a direct `param.cgi` write: an administrator can change `AlarmActionHost` there without re-entering the password, so treat camera administrators as trusted with these credentials.
- Request bodies and stack copies holding secrets are zeroed after use.

### Residual risk

- AXParameter stores `password`-typed values unencrypted on the device's flash. A root compromise or physical flash extraction still exposes them; there is no Axis keystore for ACAPs.
- The loopback listener (`127.0.0.1:8080`) trusts that only the device's Apache reaches it. Another process **on the camera** (e.g. a malicious ACAP) could call the API directly without device authentication. Only install ACAPs you trust.
- **Rotate any credential that was stored by an older "Anti-Tailgating" build**, some of which kept it as a plain `String` readable through `param.cgi`.

### Operational notes

- `virtual_input` and `a9210_output` check the device's reply, not just the HTTP status: Axis devices report some refusals (such as an invalid port) as `200` with an error body, which is recorded as a failed request.
- A `custom_http` POST/PUT whose payload starts with `{` or `[` is sent as `application/json`, unless the custom header sets `Content-Type`.
- `/admin/status` → `health` reports whether the AOA subscription is live (the app retries every 30 s if not) and whether the alarm event is declared; the dashboard shows a warning banner when either is down.
- A second tailgate while the alarm is still raised produces a fresh `false→true` edge on the TailgatingAlarm event, so action rules fire for each tailgater.
- The digital-input trigger debounces edges closer than 500 ms (relay chatter = one token).

### Replacing the "Anti-Tailgating" app

AOA Entry Verify has its own application name (`aoa_entryverify`), so it installs **next to** the older `antitailgate` app instead of upgrading it. Both use the same internal port, so only one can run:

1. Note the old app's settings, then stop and remove it.
2. Install AOA Entry Verify and enter the settings again (they are not carried over).
3. Point badge-read senders at `/local/aoa_entryverify/ingest/badge-read`, and re-create action rules on the new app's TailgatingAlarm event.

## Project Structure

```
app/
├── manifest.json          # ACAP manifest (schemaVersion 1.9.0)
├── main.c                 # Entry point, GMainLoop, signal handling, shutdown watchdog
├── version.h              # APP_VERSION (build.sh checks it matches the manifest)
├── config.c / config.h    # AXParameter get/set + fallback file (raw layer)
├── settings.c / settings.h# Validated in-memory config snapshot + change callbacks
├── json_util.c / .h       # Strict flat-object JSON parser (UTF-8, no dup keys)
├── validate.c / validate.h# Field validators (host/url/header/scenario/pin/numeric)
├── token_manager.c / .h   # Token queue, GMutex, expiry timer, history, session stats
├── event_subscriber.c/.h  # AXEvent subscription to AOA line-crossing (idempotent)
├── event_publisher.c/.h   # AXEvent declaration + stateful TailgatingAlarm
├── alarm_handler.c / .h    # Outbound action dispatch (libcurl, TLS modes, worker pool)
├── web_server.c / .h      # CivetWeb server on 127.0.0.1:8080 (proxy-only handlers)
├── civetweb.c / .h        # Vendored CivetWeb v1.16, sha256-pinned by build.sh (MIT)
├── test/                  # Host-side unit tests (json_util, validate) — run_tests.sh
└── html/
    ├── index.html         # Dashboard + Settings SPA (strict CSP, no inline JS)
    ├── app.js             # Polling, DOM updates, settings
    └── style.css          # Responsive styling
Dockerfile                 # Multi-arch ACAP build (axisecp/acap-native-sdk:12.10.0, digest-pinned)
build.sh                   # Build helper (--no-cache; verifies CivetWeb sha256)
docs/                      # Documentation
```

## Tests

Pure modules (JSON parser, validators) have host-side unit tests that need no
device or SDK:

```bash
app/test/run_tests.sh      # compiles + runs in an Alpine container
```

## Documentation

- [Requirements](docs/requirements.md)
- [Architecture](docs/architecture.md)
- [API Reference](docs/api-reference.md)
- [Developer Guide](docs/developer-guide.md)
- [Camera Credentials](docs/camera-credentials.md)
- [Learnings](docs/learnings.md)
