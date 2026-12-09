# Web UI (`ui/`) — M5

A Preact + TypeScript single-page app built with Vite, built into the
firmware image and served by `espos_httpd`. It talks only to the
versioned REST API in [rest-api.md](rest-api.md) and gets live state over the SSE
stream — no polling, no coupling to firmware internals.

Pages: **Status** (WiFi, SignalK, device, access, last crash), **WiFi** (join /
scan / saved networks / portal), **SignalK** (token state and actions,
delta stream, discovered servers, manual server), **Config** (every
namespace rendered from `GET /config/schema`: types, ranges, enums,
secrets, restart-required marker, export/import JSON, reset section; an
import shows what will change and what will be skipped before it writes),
**Logs** (live log ring with filter, follow, download, runtime log level),
**OTA** (running image and slot state, confirm/rollback, manifest check
with the available build, install with progress, install from a URL,
update-source settings). Plus the **login page**, which is not a tab: it
replaces the app while the device wants a key this browser does not hold.

## Links to the firmware's project

A firmware can point the UI to its project page, its manual and its issue
tracker. Set them in the firmware's `sdkconfig.defaults`:

```ini
CONFIG_ESPOS_PROJECT_URL="https://github.com/you/your-firmware"
CONFIG_ESPOS_DOCS_URL="https://github.com/you/your-firmware#readme"
CONFIG_ESPOS_SUPPORT_URL="https://github.com/you/your-firmware/issues"
```

Each is optional. The UI reads them from `links` in `GET /system/info`
([rest-api.md](rest-api.md)) and shows:

* a **Help** link in the header, when the docs URL is set;
* a **Links** row in the Device card on the Status page, with the ones that are set;
* the same row in the **Running firmware** card on the OTA page.

Only `http://` and `https://` addresses become links. They open in a new tab
(`rel="noopener noreferrer"`). A firmware that sets none of the three looks
the same as one built before this existed.

## Login

Authentication is the device's decision ([security.md](security.md)): with
`httpd.api_key` unset there is no login and the UI behaves as it always did.
Once a key is set, the shell asks `GET /api/v1/auth/status` at startup and
shows the login page when the answer is "required, not authenticated"; a
`401` on any later call (the session expired, the device rebooted, the key
changed) brings the page back. The page posts the key to `/api/v1/auth/login`
and gets the `espos_sid` cookie, which `fetch()` and `EventSource` then send
by themselves — every call goes out with `credentials: "same-origin"`. After
a login the app is mounted afresh with a new event stream, so nothing has to
retry what it failed to load while logged out. **Log out** in the header
posts `/api/v1/auth/logout`.

Two conveniences on the Config page and Status page: `httpd.api_key` has a
**Generate** button (20 characters from an alphabet without look-alikes,
shown once in full — write it down; after Save every browser, the designer
and any script need it), and Status has an **Access** card saying whether the
device is open or keyed and how this very page got in (cookie, Bearer, the
setup portal). A firmware built with `CONFIG_ESPOS_HTTPD_AUTH_REQUIRED=y`
and no key yet answers `403 auth_unconfigured`; the login page then explains
that the key is set from the portal network.

In development the page is not served by the device it talks to — the Vite
dev server proxies `/api` to a device or to the mock — so `Origin` never
equals `Host` and the device would refuse every cookie-authenticated save.
`npm run dev` therefore keeps the key in `sessionStorage` and sends it as
`Authorization: Bearer` on every call as well (the cookie is still taken, for
`EventSource`). The built bundle on a device uses the cookie only. A bundle
built for another origin sets `VITE_ESPOS_BASE` to an absolute API URL and
gets the same Bearer behaviour.

## Working on it — no hardware needed

```sh
cd ui
npm ci
npm run dev            # http://localhost:5173, API mock started in-process
ESPOS_API=http://192.168.0.118 npm run dev     # proxy /api to a real device…
ESPOS_API=http://127.0.0.1:<port> npm run dev  # …or to the host harness (test/host/espos_httpd_test)
```

`mock/core.ts` implements the API contract and `mock/server.ts` serves it over node:http
(Node runs both as TypeScript directly, zero deps). The mock has a
simulated WiFi state machine, discovery + token flow, a log ring, SSE, and
the authentication (`/auth/*`, `/system/ping`, Bearer and cookie, the
throttle; set `httpd.api_key` on the Config page to see the login page), and
regenerates the config schema from the real descriptors via
`components/espos_config/tools/espos_gen_config.py` when python3 is present. It is the reference
"device" for UI development; when the API changes, change the mock and the
docs together. `npm test` runs its tests (`node --test`).

### Demo build

`npm run build:demo` writes `ui/dist-demo/`: the same pages, answered by
`mock/core.ts` running in the browser instead of a device. It is what the
espOS Manager shows behind its demo devices, so a visitor can click through
a device's web UI with no device anywhere. Every release attaches it as
`espos-ui-demo-<version>.tar.gz`, with a `.sha256` (`ui-demo.yml`).

* `?device=` picks the device: `cockpit`, `ble-gateway` or
  `zigbee-coordinator` (`src/demo/profiles.ts`). Each has the config schema
  its firmware builds, generated before the build from the same descriptors
  (`scripts/demo-schemas.ts`), and only the optional pages its firmware has.
  `?version=` sets the firmware version shown, so the page agrees with the
  manager that links to it.
* Read-only: every `PUT`, `POST` and `DELETE` gets 403 with the message
  "Demo: view only", which the pages show like any other refusal. The device
  starts settled (joined, approved, streaming) and keeps moving: uptime, the
  log ring, the SignalK and BLE counters.
* Nothing leaves the page. The transport (`src/transport.ts`) and the router
  (`src/router.ts`) are swapped for `src/demo/` versions at build time, so
  the device's bundle carries none of this. The demo router keeps the page in
  `?page=`, because it is published as static files under a path of someone
  else's server, which answers `/wifi` with 404.
* Addresses come from the documentation ranges: 192.0.2.0/24 and locally
  administered MACs.

`npm run build` type-checks (strict, `noUncheckedIndexedAccess`), bundles
(~18 KiB gzipped in total) and writes `components/espos_httpd/ui-dist/` — every file gzipped as
`<name>.gz`, nothing else. `espos_httpd` embeds every file of
`components/espos_httpd/ui-dist` in the app image (`target_add_binary_data`,
`CONFIG_ESPOS_HTTPD_UI_EMBED`, about 25 KiB), so an OTA update brings the
page that matches the firmware. The LittleFS `storage` partition is written
by `idf.py flash` only, never by OTA: a page served from it stays the one
flashed over USB however many updates follow, and a page older than the
API it talks to misbehaves in ways that look like firmware bugs.
`espos_project_ui_partition()` still packs the bundle into
`build/storage.bin`, for files the built-in bundle lacks. A firmware with
pages of its own embeds its bundle instead of espOS's by naming it before
`project()` ([Pages from a firmware](#pages-from-a-firmware)); a bundle
handed only to `espos_project_ui_partition(DIR ...)` is served from storage
and updated by USB flash only. `GET /system/info` → `ui` says which source is served
(`embedded`, `storage` or `placeholder`), and the boot log says so too.

## Serving rules (firmware side)

* `<path>.gz` first, sent with `Content-Encoding: gzip` regardless of
  `Accept-Encoding` (all browsers accept it; `curl --compressed`).
* `/assets/*` is content-hashed → `Cache-Control: immutable` for a year;
  `index.html` → `no-cache`, so a new bundle is picked up on reload.
* Unknown extension-less paths → `index.html` (SPA routing with
  `history.pushState`); unknown files with an extension → JSON 404.
* Static serving is the 404 fallback for `GET`, not a wildcard handler, so
  API handlers registered later by other components are never shadowed.
* `..` and `//` in a path are refused.

## Design notes

* State lives in tiny subscribable stores fed by one `EventSource`
  (`src/api.ts`); pages `useStore()` what they show. `EventSource`
  reconnects on its own (`retry: 3000`), the header shows the link state.
  A stream the device *refused* (a `401` after the session ended) is closed
  by the browser for good; `api.ts` notices, asks `/auth/status`, and either
  reopens it or hands over to the login page.
* `authStore` (`open | ok | login | unconfigured`) is what `mount.tsx`
  renders from: the app, keyed by session so a fresh login remounts it, or
  the login page. Every helper in `api.ts` flips it to `login` on a `401`.
* No component library, no router package: a 30-line history router and
  ~120 lines of CSS with light/dark via `prefers-color-scheme`.
* The Config page is generic: adding a key to a descriptor JSON adds a
  field. Secrets render as set/not-set with Set/Change/Clear (the sentinel
  `********` is never sent back as a value). Numbers/enums/booleans get the
  matching control; `x-espos-unit`, ranges and `maxLength` are shown as
  hints; `x-espos-restartRequired` keys carry ↻ and a save of one offers a
  reboot.
* Destructive actions (reboot, factory reset, forget network/token,
  erase core dump, reset section) confirm first.

## Log ring (`espos_log`)

`espos_log_init()` hooks `esp_log_set_vprintf`: each console line is also
kept in a byte ring (`CONFIG_ESPOS_LOG_RING_SIZE`, default 16 KiB) as
`[u16 len][text]`, colour codes stripped, sequence-numbered, oldest
overwritten first; the previous vprintf still runs, so the console is
unchanged. Log v2's prefix/message/newline calls are gathered into one
record; a message longer than `CONFIG_ESPOS_LOG_LINE_MAX` is truncated
and closed. A FreeRTOS timer (500 ms) publishes the `logs` SSE event when
new lines arrived — never from inside the logging call, so nothing can
recurse or block a logger on a slow SSE client. `main.c` calls it before
anything else to catch the boot log; `espos_httpd_start()` calls it too
(idempotent).

## Pages from a firmware

The page list is a registry, not a constant: `ui/src/routes.ts` holds the core
pages and `registerPage()` adds to it, the same shape as
`espos_httpd_register()` and `espos_config_add_descriptor()` on the C side.

A firmware that wants its own page keeps a small Vite project of its own and
uses espOS's entry point:

```ts
// <firmware>/ui/src/main.tsx
import { registerPage, mount } from "../../espos/ui/src/mount";
import { TanksPage } from "./pages/tanks";

registerPage({ path: "/tanks", title: "Tanks", page: TanksPage, order: 35 });
mount();
```

`order` places the tab (core pages sit on 10–70); registering an existing
path replaces that page, which is how a firmware puts its own Status screen
in front. Build it the same way espOS builds its own — `npm run build` to
its own `dist-gz/` — and name that directory in the root `CMakeLists.txt`
before `project()`:

```cmake
idf_build_set_property(ESPOS_HTTPD_UI_DIR "${CMAKE_CURRENT_LIST_DIR}/ui/dist-gz")
project(my_firmware)
espos_project_ui_partition()   # same directory, for builds with the embed off
```

`espos_httpd` then builds that bundle into the app image in place of its own
(`CONFIG_ESPOS_HTTPD_UI_EMBED`), so an OTA update brings the firmware's pages
too, and `espos_project_ui_partition()` defaults to it. With the embed on,
storage answers only paths the built-in bundle has no file for. A device
keeps whatever a USB flash last wrote there, so a file a later release
dropped can still be served from it; the bundle's own pages never are. The
storage copy is what a build with the embed off serves. A plain file kept beside its `.gz` is not embedded twice. It is a build
property, not a prologue option, so a firmware that takes espOS from the
component registry sets it the same way. A bundle that is only passed as
`espos_project_ui_partition(DIR ...)` is served from `storage`, which OTA
never writes; the build says so. Your bundle replaces espOS's, so it counts
against the app slot like any code: espOS's own is about 25 KiB.

### Pages that are not always there

A route may declare `available()`, awaited when the app mounts; the tab
appears only if it resolves true. While a gated tab is missing, the shell asks
again after 2, 5 and 10 seconds: the HTTP server is up before `espos_sk` and
`espos_ble` register their routes, so a page loaded right after boot can see a
404 from a component that is there. The BLE page uses it:

```ts
{ path: "/ble", title: "BLE", page: BlePage, available: () => endpointExists("/ble/status") }
```

`endpointExists()` treats a 404 as "the component is not in this build" and
anything else — a 500, a dropped connection — as no evidence either way, so a
momentarily busy device does not lose a tab. The shell paints the ungated
pages first and adds the rest when they answer, rather than holding a blank
page while it decides.

The Flow page does the same against `/flow`, so it appears on a firmware that
builds `espos_flow` and nowhere else — neither of espOS's own consumers links
it, and neither shows the tab.

The SignalK page asks `/sk/status`. A firmware without `espos_sk`, such as a
Zigbee coordinator that talks to Zigbee2MQTT, shows neither the tab nor the
SignalK card on the Status page. Both use `skInBuild()` in `src/api.ts`, which
keeps a yes for the page's lifetime and asks again after a no, so a 404 from a
device that is still registering its routes does not hide the page until a
reload. The Status card reads its latest answer from `skBuiltStore`, so it
comes back with the tab when the shell asks again after boot. No firmware
declares anything for any of the three.
