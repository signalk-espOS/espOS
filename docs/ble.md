# BLE gateway

`espos_ble` bridges Bluetooth Low Energy devices to
[signalk-server](https://github.com/SignalK/signalk-server)'s BLE provider
API. Optional: it only enters the build when the component is present and
Bluetooth is enabled in sdkconfig.

## What it is not

The gateway is a **dumb, stateless bridge**. It does not decode sensors, does
not name SignalK paths, does not publish deltas, and holds no device model.
Raw advertisements and GATT bytes go to the server; signalk-server (with
`bt-sensors-plugin-sk`) owns every decision about what a device is, which
characteristics to read, and how the values map to SignalK.

That is why there is almost nothing to configure here. Which devices to talk
to and how arrives at runtime, as `gatt_subscribe` commands from the server.
A gateway that is reflashed keeps working the moment it reconnects, because
none of that state was ever its own.

## Two channels

Both authenticate with the token `espos_sk` already holds — the gateway never
runs an access request of its own.

```text
POST http(s)://<server>/signalk/v2/api/ble/gateway/advertisements
     Authorization: Bearer <jwt>
     {"gateway_id","mac","hostname?","uptime","free_heap","devices":[{"mac","rssi","name?","adv_data?"}]}

WS   ws(s)://<server>/signalk/v2/api/ble/gateway/ws
     Authorization: Bearer <jwt>          (header on the upgrade request)
     out: hello, status, gatt_connected, gatt_disconnected, gatt_data, gatt_error
     in:  hello_ack, gatt_subscribe, gatt_write, gatt_close
```

The `hello` carries `gateway_id`, `mac`, `hostname`, `firmware` and the GATT
counts (`max_gatt_connections`, `active_gatt_connections`). `gateway_id` is
the Bluetooth MAC, never the hostname: the server names the gateway's
provider (`ble:gateway:<id>`) and its GATT claims after it, so a renamed
device would come back as a new gateway. The name the Admin UI shows is
`hostname`, `net.hostname` or its default `espos-<id>`
([net.md](net.md)), in the `hello` and in every POST, so a gateway with
`ble.control_ws` off has one too. It is read when the gateway starts, which
is also when a new hostname takes effect.

Wire-format details that are contract, not taste (see signalk-server's
`packages/server-api/src/typebox/ble-schemas.ts`):

* keys are snake_case;
* advertisement `adv_data` is **UPPERCASE** hex while GATT `data` is
  **lowercase** — two different encoders, deliberately;
* the JWT is an `Authorization: Bearer` **header on both channels**, the
  WebSocket upgrade included. signalk-server's gateway upgrade handler
  authorizes from the header, the query string or a cookie; the header is
  the one that keeps the token out of URL and proxy logs;
* an empty token means the `Authorization` header is **omitted entirely**,
  which is correct against a server running without security.

### Authentication and TLS

The POSTs go through `espos_sk_http_post_stream()` and the control socket's URI
comes from `espos_sk_ws_url()` ([signalk.md](signalk.md), "HTTP requests to
the server"), so the gateway has no HTTP code of its own and follows the
selected server exactly: the token is a per-call snapshot of what `espos_sk`
holds, a 401/403 on a POST is reported to the token machine rather than
answered with an access request, and the scheme is `http`/`ws` or, when the
firmware talks to the server over TLS (`sk.scheme`, on by default when the
server advertises it),
`https`/`wss` — verified against the bundled Mozilla roots like the delta
stream, so a self-signed server certificate is refused. The control socket is
torn down and re-dialled when the server's host, port **or scheme** changes,
and again after it ends, whether the connection dropped or the server closed
it with a close frame: 1 s later, then backing off to about 60 s while attempts
keep failing. Each attempt reads the token again, and a 401/403 on the
upgrade or a 4401 close is reported to the token machine like a rejected
POST, once per token. esp_websocket_client's own reconnect is off because it
resends the token the client was built with.

### GATT frames are queued, not sent from the Bluetooth task

Every frame of a GATT session (`gatt_connected`, `gatt_data`,
`gatt_disconnected`, `gatt_error`) is serialised where it happens and put in
one queue; the gateway task sends it. The Bluetooth stack task never waits on
the socket, and a frame that meets a busy socket is delayed, not lost: when a
send fails it goes back to the head of the queue and is retried, so the order
the server sees is the order things happened. A BMS that answers each command
once over its notify characteristic relies on that; one lost `gatt_data` is a
lost reply.

The queue survives a re-dial to the same server: frames queued while the
socket is down go out once the new socket has sent its `hello`. A change of
server closes the GATT sessions the old server opened and empties the queue,
counting its frames in `gatt_dropped`: the new server never opened those
sessions. One drain sends for at most 500 ms, so a slow socket cannot hold
back the advertisement POSTs. It holds
`CONFIG_ESPOS_BLE_GATT_QUEUE_DEPTH` frames (16 by default); when it is full
the oldest frame is dropped and counted in `gatt_dropped`. The gateway task
also sends each socket's `hello`, before anything else, and tries again
every second until it goes out. `status` is not queued: the next one replaces it, so one that
misses its 100 ms window is dropped. A send that fails partway through a
frame ends the connection, so the retry goes out whole on the next socket;
the server can see a frame twice, but never a torn one.

## GATT writes: `with_response`

Every write in `init[]` and the direct `gatt_write` command may carry an
optional `with_response` flag. (`periodic_write[]` is part of the server-side
protocol but is **not implemented here yet**; a server that sends it gets no
writes.) **Absent means
write-with-response**, matching the server-side default and the behaviour of
every gateway that predates the flag.

It matters because some peripherals — JK-BMS and Daly-BMS among them — reject
write-with-response on their command characteristic with a GATT "Write not
permitted" and accept only write-without-response.

The subtlety worth knowing: a write-without-response generates **no
completion event**. Anything that sequences writes must not wait for one.
This implementation handles that in two places — `ble_gattc.c` synthesises the
callback the stack will never send, and the gateway additionally puts a 3 s
deadline on each init write. Without both, honouring the flag would leave a
session stuck in initialisation forever: never subscribing, never reporting,
never resuming the scan.

## Configuration

Namespace `ble` (see `components/espos_ble/config/ble.json`); everything is
editable in the web UI. The gateway reads these settings when it starts, so
a change takes effect after a restart; the Config page offers one when you
save. Note NVS caps key names at 15 characters, which is why they read
`scan_int_ms` rather than `scan_interval_ms`.

| key | default | notes |
|-----|---------|-------|
| `enabled` | `true` | master switch; a firmware that carries the gateway as an extra can ship it off with `espos_config_set_default(ble enabled false)` ([config](config.md#a-different-default-for-one-firmware)) |
| `active_scan` | `false` | see the P4 warning below |
| `coded_phy` | `false` | also scan the LE Coded PHY (long range); BLE 5 builds only, each PHY gets half the window |
| `scan_int_ms` / `scan_win_ms` | 320 / 160 | window ≤ interval; the ratio is the duty cycle |
| `post_int_ms` | 2000 | the longest a partial batch waits, and the wait after a failed POST; a full batch goes out at once |
| `status_int_ms` | 30000 | status frame cadence on the control WS |
| `max_pend_ads` | 500 | ring buffer depth; oldest dropped when full |
| `control_ws` | `true` | off = advertisements only, which is all beacons need |
| `max_gatt_sess` | 3 | concurrent GATT sessions; at most `CONFIG_ESPOS_BLE_GATTC_MAX_CONN`, see below |

The ring and the POST batch each reserve a fixed-size record per advertisement.
With a 62-byte legacy payload this is 76 bytes, including the six address
bytes, RSSI, length, a millisecond timestamp and alignment. The gateway
formats the MAC and reads the local name from the payload when writing the
POST. With that 62-byte limit the default 500 slots need 38,000 contiguous
bytes. A BLE 5 build with PSRAM defaults `CONFIG_ESPOS_BLE_ADV_DATA_MAX` to 251,
which makes a record 264 bytes and the same 500 slots 132,000 bytes. On a board
without PSRAM the gateway limits the ring to about a quarter of the largest free
block at startup, with a floor of ten slots.

The gateway counts the JSON bytes for Content-Length, then writes the same
snapshot in pieces of up to 256 bytes. This keeps the batch on the heap and
the temporary JSON buffer on the gateway task's stack, independent of how
many advertisements the POST contains.

Three sessions is espOS's default, not a limit of the Bluetooth stack.
`CONFIG_ESPOS_BLE_GATTC_MAX_CONN` (default 3, range 1–7) sizes the session
table, and `max_gatt_sess` is clamped to it when the gateway starts. The
setting's maximum in `config/ble.json` is 3 as well, so a firmware built for
more raises both. Each link also has to fit what the stack is built for:

- Bluedroid: `CONFIG_BT_ACL_CONNECTIONS`, default 4.
- The controller: on the ESP32, `CONFIG_BTDM_CTRL_BLE_MAX_CONN` (default 3,
  1 KB of static DRAM per link); on the ESP32-P4, the C6 co-processor's.

The real ceiling is the smallest of the three.

## Targets

One backend covers both cases; only the controller bring-up differs.

**Bluedroid as a GATT client only.** `espos_ble` registers no GATT server,
answers no security request and reads and writes with
`ESP_GATT_AUTH_REQ_NONE`, so a peripheral that insists on pairing cannot be
used. The gateway example builds Bluedroid without the GATT server and SMP
(`CONFIG_BT_GATTS_ENABLE=n`, `CONFIG_BT_BLE_SMP_ENABLE=n`); on an ESP32 that
saves 125 KB of flash and 4 KB of static DRAM. `espos_prov`'s BLE
provisioning would need both (protocomm serves a GATT server and sets SMP
parameters), but it cannot share a firmware with `espos_ble` in any case: see
[provisioning](provisioning.md#it-cannot-share-a-firmware-with-espos_ble).

**Native Bluedroid** (ESP32, C3, S3, C6): the chip's own radio.

**Experimental NimBLE on classic ESP32.** Select NimBLE in ESP-IDF, enable
the central and observer roles, the GATT client and connections while scanning,
then enable `CONFIG_ESPOS_BLE_NIMBLE`. Set both `CONFIG_BT_NIMBLE_MAX_CONNECTIONS`
and `CONFIG_BTDM_CTRL_BLE_MAX_CONN` to at least `CONFIG_ESPOS_BLE_GATTC_MAX_CONN`.
Bluedroid remains the default. As with Bluedroid, an active scan forwards a
scannable advertisement and its scan response as one record, and GATT sessions
opened at the same time connect one after another. Up to four advertisements
wait for their responses at once, each for at most 100 ms; with more
advertisers answering in between, the oldest is forwarded without its
response, and the response that follows as a record of its own. NimBLE cannot
stop a scan while a connect runs, so a scan suspension (setup portal, network
loss, firmware update) cancels a connect in progress; its session reports
`connect cancelled` and can be opened again. A write with response longer than
the MTU allows goes as a long write, as Bluedroid sends it; a write without
response that long is refused. Passive scanning and HTTP
forwarding were measured on an ESP32-WROOM in a build that also carried the
streamed POSTs and compact records, before the backend changes that followed;
active scanning and GATT sessions are not tested against real peripherals.

**BLE 5 extended scanning where the build has BLE 5.0.** Bluedroid builds
either the BLE 4.2 legacy scanner or the BLE 5.0 extended one, never both
(IDF refuses `BT_BLE_42_FEATURES_SUPPORTED` and `BT_BLE_50_FEATURES_SUPPORTED`
together), and `espos_ble` follows whichever sdkconfig selected. IDF picks 4.2
on the classic ESP32 and 5.0 on every other chip, the P4 included (its C6
co-processor forwards the extended commands, below). The extended scanner
hears legacy advertisements too, as extended reports, so nothing a 4.2 build
saw goes missing; on top it hears devices that advertise only with extended
PDUs, which a 4.2 build cannot see at all, and with `coded_phy` it also
listens on the LE Coded PHY that long-range sensors use. Two differences to know:

* A long extended advertisement arrives as a chain of reports, which the
  backend reassembles, up to four chains at a time. One that does not fit
  `CONFIG_ESPOS_BLE_ADV_DATA_MAX` (251 bytes on a BLE 5 build with PSRAM, 128
  without), that the controller truncated, whose chain was not finished
  within 100 ms, or whose AD structures do not parse is dropped whole and
  counted in `ext_adv_dropped`, never forwarded cut in the middle of an AD
  structure. When more chains are lost at once than it can keep track of,
  the backend restarts the scan (logged as a warning): only then can no
  leftover report of a lost chain be taken for a whole advertisement.
* GATT connections use the extended create connection on the default PHY, so
  a sensor heard only on the Coded PHY shows up in scans but cannot be
  connected to yet.
* With `active_scan` on, a scan response arrives as its own report and is
  forwarded as a separate advertisement from the same address; the legacy
  scanner delivers it appended to the advertisement.

`GET /api/v1/ble/status` says which scanner is running in `scan_mode`.
`scan_mode: "extended"` has run on an ESP32-C5 and on a P4 whose C6 slave
ran esp_hosted 3.0.9 (2026-11-22).

**The ESP32-C5 only with PSRAM.** BLE plus WiFi plus the SignalK client does not
fit in its internal RAM alone. With its 8 MB of PSRAM in use it does: the gateway
example's `sdkconfig.defaults.esp32c5` moves the Bluedroid host, small allocations
and TLS buffers out of internal RAM. The gateway task's own stack
(`CONFIG_ESPOS_BLE_STACK_SIZE`) goes to PSRAM too, through
`CONFIG_ESPOS_BLE_STACK_IN_PSRAM`, which defaults on when both `CONFIG_SPIRAM` and
`CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM` are set (except on the P4, which has internal RAM to spare). That configuration has been run on one
Waveshare C5 board. Measurements and the caveats are in
[hardware.md](hardware.md#the-esp32-c5-as-a-ble-gateway). The P4 is the target in
daily use here; a C6, S3 or ESP32 builds and is expected to work but has not been
run on hardware.

**No scanning without a network.** The gateway suspends scanning until the
station has an address and again whenever the link drops, through the same
counted hold the setup portal uses. It has nowhere to post until then anyway, and
on a single shared radio a 50 % scan duty cycle can stop the association
completing. On the C5 above, every join failed with reason 36 until the scanner
stopped.

**No scanning during a firmware update.** The same kind of hold covers an OTA
download and a radio co-processor update. espOS posts `ESPOS_EVENT_UPDATE_STARTED`
and `_FINISHED` around both, and the gateway scans again afterwards, whether the
update failed or not. A download needs airtime and internal RAM, and the scan
spends both; missing advertisements for the length of a download is cheaper than
a failed update.

**ESP32-P4**: no radio at all. Bluedroid's HCI is routed at an ESP32-C6
co-processor over esp_hosted's SDIO transport (`CONFIG_ESP_HOSTED_HOST_FEAT_BT`
plus the IDF stack you already select, `CONFIG_BT_BLUEDROID_ENABLED`, with
`CONFIG_BT_CONTROLLER_DISABLED`). esp_hosted 3.0 removed the 2.x keys
`CONFIG_ESP_HOSTED_ENABLE_BT_BLUEDROID` and `..._BLUEDROID_HCI_VHCI` — see the
[key table](wifi.md#esp_hosted-2x-3x-key-names) — and moved the stack glue out
of the hosted core into an adapter the application binds once:

```c
esp_hosted_init();
esp_hosted_connect_to_slave();
esp_hosted_bt_host_stack_cfg_t cfg = ESP_HOSTED_BT_HOST_STACK_CONFIG_BLUEDROID();
esp_hosted_bt_host_stack_setup(&cfg);   /* controller up + HCI bound */
esp_bluedroid_init();                   /* the app still owns the stack */
esp_bluedroid_enable();
```

`espos_ble` does this for you in `controller_up()`. Three things about that path
are easy to get wrong:

1. **Order is load-bearing — and now upstream's job.** The remote controller
   must be initialised *and enabled* before the HCI driver is attached, because
   enabling it is what populates the driver's function pointers. Attaching
   first faults on the first call through them, and the `BT_HCI:
   command_timed_out opcode: 0xc03` (HCI_Reset) that follows is a symptom of
   the host crash, not an independent fault. espOS hand-rolled that sequence
   through 0.13.x; `esp_hosted_bt_host_stack_setup()` now owns it and adds the
   bounded wait for the co-processor's controller that the hand-rolled version
   never had.
2. **BLE 5.0 over the bridge.** Early esp_hosted builds did not forward the
   extended HCI commands over SDIO, so the P4 used to scan legacy. A bench run
   on IDF 6.1.1 (2026-11-22, C6 slave on esp_hosted 3.0.9) had extended
   scanning and the Coded PHY working through the bridge, with no
   advertisements dropped. 3.0.9 is the lowest slave version tested: a stock
   Waveshare slave (esp_hosted 2.x) is untested, and if it drops the extended
   commands the P4 scans nothing until the C6 is updated ([hardware →
   Updating the C6](hardware.md#updating-the-c6-co-processor-firmware)).
   GATT connections over the bridge are not verified yet.
3. **Passive scan.** Active scan needs the C6 to transmit SCAN_REQ over SDIO,
   which is unreliable and can silence advertisements entirely
   (esp-hosted-mcu#180). `active_scan` defaults to false for this reason.

A stock C6 slave already reports `capabilities: 0xd` = WLAN_SDIO + BT_SDIO +
BLE_ONLY, i.e. HCI over SDIO is present. Legacy scanning needs nothing
reflashed on the co-processor; extended scanning has been tested only with a
slave on esp_hosted 3.0.9 (point 2 above). If the radio sees nothing at all while HCI is alive, suspect the
antenna: the C6-MINI-1U module has no PCB antenna and needs an external 2.4
GHz one on its IPEX connector.

### When the controller cannot start at all

`esp_bt_controller_init()` needs roughly **24 KB of internal RAM in one
contiguous block**, and it competes for it with the WiFi driver. On a part where
internal RAM is tight that block may not exist even when plenty of memory is
free, and the failure looks like a radio fault rather than a shortage. The ROM
reports it as:

```
W BLE_INIT: r_ble_controller_init failed 257
```

`257` is `0x101`, which is plain `ESP_ERR_NO_MEM`. espOS logs both numbers that
matter beside it, because the total is the misleading one:

```
E espos_ble_backend: bt_controller_init: ESP_ERR_NO_MEM -- internal heap 33040 B
  free, largest block 16384 B; the controller needs ~24 KB CONTIGUOUS
```

Measured on a Waveshare ESP32-C5 (199 KB internal, single core, IDF v6.0.3),
with the WiFi station, the HTTP server and the SignalK client running: 33 KB
free, largest block 16 KB, and the call fails **having allocated nothing**.
Freeing *total* heap does not help — capping WiFi buffers (~40 KB) and trimming
Bluedroid (64 KB of image) both left it failing. With the station not started at
all the same image measures 77 KB largest and the controller starts, uses
23.8 KB and scans.

`espos_ble_reserve_controller()` exists for this: it claims the controller's
block before a station is started, and nothing else — not the advertisement
ring, which sizes itself from the largest free block and, run that early,
measures an untouched heap and took 224 entries (28 KB), after which
`esp_wifi_init()` got 1 of the 10 rx buffers it asked for.

It is **opt-in**, and `espos_start()` does not call it, because reserving does
not create memory. On the C5 above, reserving let the controller start and then
`espos_sk_start()` failed `ESP_ERR_NO_MEM` instead. That part is simply at its
ceiling on WiFi + SignalK alone, which it says itself:

```
I espos_skws: notification lowMemory: alarm (internal RAM exhausted)
I espos_skws: notification tlsMemory: warn (largest free internal block 5 KB,
  need 24 KB for a TLS handshake)
```

Where a module has PSRAM, that is the answer rather than reordering — the C5
modules carry an 8 MB die (`Found 8MB PSRAM device`) that a default build leaves
switched off, and the gateway example now switches it on
([hardware.md](hardware.md#the-esp32-c5-as-a-ble-gateway)). Note that on C5 rev
v1.0 IDF warns PSRAM contents are not encrypted even with flash encryption on,
and that example puts TLS buffers there; hardware.md says why and what to weigh.

## Status and troubleshooting

`GET /api/v1/ble/status` (and the `ble` SSE event) report the counters
described in [rest-api.md](rest-api.md). Reading them:

* `scan_hits` == `adv_received` — intake is keeping up. On the extended
  scanner a gap up to `ext_adv_dropped` is reassembly, not intake.
* `adv_dropped` rising — advertisements are lost before they are posted. It
  counts both the ones the full buffer sheds and the few that arrive while
  the buffer is locked (the Bluetooth task never waits for it), so a small
  count can come with a healthy link. A count that keeps climbing almost
  always means the buffer is full: advertisements arrive faster than they
  reach the server. Check the Signal K link first (`GET /api/v1/sk/status`):
  nothing is posted while it is down. Then `post_fail`: after a failed POST
  the gateway waits `post_int_ms` before it tries again. While POSTs
  succeed, the interval is not the limit, because a full batch goes out as
  soon as it is waiting: `CONFIG_ESPOS_BLE_POST_BATCH_MAX` advertisements
  (40 by default), or the whole buffer when `max_pend_ads` is smaller. A
  larger `max_pend_ads` bridges a short outage but cannot make up a steady
  shortfall. The count is exact and runs since the gateway started, so watch
  whether it rises rather than whether it is zero.
* `gatt_dropped` rising — GATT frames were lost before the control socket
  took them: the queue was full, or there was no memory to serialise one.
  `gatt_pending` staying high says the socket is down or not keeping up;
  check `ws_connected` and the Signal K link. A deeper queue
  (`CONFIG_ESPOS_BLE_GATT_QUEUE_DEPTH`) bridges a longer outage at the cost
  of heap.
* `post_fail` rising with `ws_connected: false` — a server or token problem,
  not a BLE one; check `GET /api/v1/sk/status` first.
* `scanning: false` while `enabled: true` — the controller refused to start;
  the boot log carries the reason.

## Host tests

`test/host/espos_ble_test` runs the wire-format logic on the linux target
(hex encoders, the advertisement ring and its drop accounting, when a POST
is due, the GATT frame queue's order, retry and drop accounting, UUID parsing
and endianness, `with_response` defaulting):

```sh
cd test/host/espos_ble_test
idf.py --preview set-target linux && idf.py build
./build/espos_ble_test.elf
```
