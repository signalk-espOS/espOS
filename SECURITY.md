# Security

## Reporting a vulnerability

Report privately through GitHub's security advisories:
<https://github.com/signalk-espOS/espOS/security/advisories/new> ("Report a
vulnerability" on the Security tab). Do not open a public issue or a
Discussion for anything that could be exploited on a device that is already
out there.

You will get an acknowledgement within seven days. A confirmed issue is fixed
in the next release and the advisory is published with credit unless you ask
otherwise. Consumers learn about it through the release notes and
`CHANGELOG.md`; there is no separate announcement channel.

## Supported versions

espOS is consumed as a git submodule and versioned pre-1.0, where a minor
bump does the work a major will do later ([docs/releasing.md](docs/releasing.md)).
Fixes go to the latest minor release line only:

| Version | Supported |
|---|---|
| latest minor release | yes |
| earlier | no — bump the submodule |

## What is in scope

espOS runs on a boat's own network next to unauthenticated NMEA traffic, and
its threat model is written down in [docs/security.md](docs/security.md).
Read that first; it decides what is a vulnerability and what is a documented
trade-off.

In scope — please report:

* a secret (WiFi password, SignalK token, signing material) reaching the
  REST API, the log ring, the SSE stream or a core dump; the API is designed
  never to return secrets;
* a way to make the device accept an OTA image that is not signed by the
  holder of the signing key, or to bypass rollback;
* memory-safety problems reachable from the network: request parsing, JSON
  handling, the WebSocket and SignalK inbound paths, BLE, the NMEA 2000 and
  candump-over-TCP paths;
* a regression of the CORS/`Content-Type` gate that lets a web page the user
  has open reboot, reset or reconfigure a device cross-origin;
* any way around the API key, the session cookie, the `Host` check against
  DNS rebinding, or the setup network's exemption rules.

Out of scope, by design, for now:

* **A device without an API key is open.** `httpd.api_key` is empty by
  default, so anyone with network access to such a device can read every
  non-secret setting, change any setting, reboot it or factory-reset it,
  just as the setup portal needs for a first setup. Reports that amount to
  "the API has no login until a key is set" are known; a way around the key
  once it is set, around the `Host` check, or around the cross-origin rules
  is in scope.
* The candump server (port 2599) and the Wyoming satellite (port 10700)
  take no key ([docs/security.md](docs/security.md#other-ports)). Their
  protocols have none; memory-safety problems in them are in scope.
* Traffic to the SignalK server is plain `http`/`ws` unless the firmware is
  talking to the server over TLS (`sk.scheme`, `auto` by default); the token travels in
  clear on the LAN. Documented, and a consumer's choice.
* Physical access: the USB/JTAG port, flash read-out, eFuse state. Hardware
  Secure Boot and flash encryption are release-overlay options a consumer
  turns on; espOS does not enable them for development boards.
* The development signing key generated on first build: it is a placeholder
  with a loud warning, not a secret.
