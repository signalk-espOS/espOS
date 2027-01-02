# NMEA 2000 gateway

`espos_n2k` bridges an NMEA 2000 (CAN) bus to the network: a TWAI
receiver and transmitter, plus a TCP server that streams frames in
**candump** format so the bus is reachable from a laptop or a SignalK
server.

Frames are `espos_n2k::CanMessage` — espOS's own small struct, not the
driver's. That is what lets the candump codec be compiled and tested on the
host, and what keeps an IDF driver change from changing the type every
consumer names.

It is board-agnostic. The application chooses the pins and bitrate;
nothing here assumes a particular panel or transceiver.

```cpp
#include "espos_n2k/twai_receiver.h"
#include "espos_n2k/twai_transmitter.h"
#include "espos_n2k/candump_tcp_server.h"

static espos_n2k::TwaiReceiver rx({
    .tx_pin = GPIO_NUM_22, .rx_pin = GPIO_NUM_21, .bitrate = 250000});
static espos_n2k::TwaiTransmitter tx;
static espos_n2k::CandumpTcpServer srv(&rx, &tx, {.port = 2599});

rx.start();    // configures the bus: pins, bitrate
tx.start();    // joins the bus the receiver configured
srv.start();   // installs its own frame callback on the receiver
```

**Start the receiver first.** IDF 6's esp_twai allocates a *node* and hands
back a handle, where the old driver was a process-wide singleton any caller
could reach. The receiver owns that node — it is the one with the pins and
the bitrate — and the transmitter joins it. A transmitter started on its own
logs that the bus is not up and stays stopped, rather than dropping every
frame in silence the way it used to.

The server takes `CONFIG_ESPOS_N2K_CANDUMP_MAX_CLIENTS` clients (3 by
default, `max_clients` in its config overrides it, 8 at most) and closes
any client past that. Its listener and each client hold a socket, and
each client a TCP connection, from the tables espOS shares with the web
server. espOS's configure check counts them, and espos.defaults has room
for the default 3. A firmware that sets `max_clients` higher in code
raises `CONFIG_LWIP_MAX_SOCKETS` and `CONFIG_LWIP_MAX_ACTIVE_TCP` by the
difference ([troubleshooting](troubleshooting.md)).

One receiver feeds several consumers. The server adds a listener of its own
when it starts, and anything else on the bus — an [NMEA 2000 node](#the-device-as-an-nmea-2000-node),
the application — adds its own with `TwaiReceiver::add_listener()`, before or
after, without taking frames from the others. There are
`CONFIG_ESPOS_N2K_MAX_LISTENERS` slots (4 by default).

N2K is 250 kbit/s; the transceiver (SN65HVD230 or similar) is the
board's business, not this component's.

## Several buses

A chip runs as many CAN buses as it has TWAI controllers, `espos_n2k::kMaxBuses`:
two on the C5 and C6, three on the P4, one on the ESP32, S3, S2, C3 and H2.
Each bus is a receiver and a transmitter with the same `bus` number, its own
pins and its own bitrate, so an NMEA 2000 backbone and an engine's J1939 bus
(250 kbit/s, or 500 kbit/s for J1939-14) can run side by side, or two NMEA
2000 segments can be bridged:

```cpp
static espos_n2k::TwaiReceiver rx_a({
    .tx_pin = GPIO_NUM_4, .rx_pin = GPIO_NUM_5, .bitrate = 250000, .bus = 0});
static espos_n2k::TwaiReceiver rx_b({
    .tx_pin = GPIO_NUM_6, .rx_pin = GPIO_NUM_7, .bitrate = 250000, .bus = 1});
static espos_n2k::TwaiTransmitter tx_a({.bus = 0});
static espos_n2k::TwaiTransmitter tx_b({.bus = 1});
```

Each bus has its own receive task (`twai_rx0`, `twai_rx1`, ...), queue and
counters, and a bus-off on one leaves the others running. The number names
the bus, not a controller: the driver takes the first free controller for
each. A bus number past `kMaxBuses - 1` is refused at `start()` with a log
line, and `ESP_ERR_NOT_FOUND` from `twai_new_node_onchip` means another
driver outside `espos_n2k` holds a controller. A bus has one receiver, which
feeds every listener on it; a second receiver on the same bus is refused, and
so is a candump server or node whose receiver and transmitter are on
different buses.

What is still one per device: `espos_n2k::Node` keeps its address and
instances under fixed settings and NVS keys, so only one bus has a `Node`
(`MultiNode` persists nothing, its identities are the firmware's, so it is
not limited this way); `GET /api/v1/n2k` reports the receiver it was registered with; and
a second candump server cannot register the mDNS service type the first one
already holds.

## Bridging two buses

`espos_n2k::Bridge` joins two buses into one network, the job of a bus
extender: every frame one side receives is sent unchanged on the other. Each
direction has a `BridgeFilter`, so traffic one segment does not need stays
where it is.

```cpp
#include "espos_n2k/bridge.h"

static espos_n2k::Bridge bridge(&rx_a, &tx_a, &rx_b, &tx_b);

espos_n2k::BridgeFilter to_b;
to_b.mode = espos_n2k::FilterMode::kAllowList;
to_b.parse_pgns("129025, 129026, 129029, 127250");  // position, COG/SOG, GNSS, heading
bridge.set_filter(espos_n2k::BridgeDirection::kAtoB, to_b);

rx_a.start(); tx_a.start(); rx_b.start(); tx_b.start();
bridge.start();
```

| Mode | Crosses |
|---|---|
| `kPassAll` (default) | everything |
| `kAllowList` | only listed frames; an empty list lets only network management through |
| `kBlockList` | everything but listed frames; an empty list blocks nothing |

A frame is listed when its PGN is in the PGN list and its source address in
the source list, an empty list matching anything. `parse_pgns()` and
`parse_sources()` read the comma- or space-separated text a settings page
stores, and refuse the whole list on a bad entry. A PDU1 PGN (PDU format
below 240, such as 59904) is entered with a low byte of 0: the low byte of
those identifiers is a destination address, not part of the PGN. Prefer PGN
rules to source rules: source addresses are claimed, not fixed, and a device
that loses a claim moves to another address, leaving its old one, and the
rule, to whoever takes it next. Network management always
crosses, whatever the filter says: address claim, ISO request and
acknowledgement, the ISO transport protocol, commanded address, group
function, PGN list, heartbeat, product and configuration information.
Without it the two segments would not be one network, and a device on one
side could claim an address already in use on the other.

`bridge.seen(dir, out, max)` lists the PGNs frames received on that
direction's near side carried, filtered or not, with a frame count, how many
the filter held back, the latest source and when: what a settings page offers
to filter, so nobody has to know PGN numbers by heart. Each side keeps up to
`PgnSeenTable::kMaxPgns` (96), in the order first seen; frames whose PGN did not
fit are counted as overflow rather than displacing an entry. `clear_seen()`
starts both lists afresh.

The filter reads only the identifier, which every frame of a fast-packet
message carries, so a message is passed or held as a whole without being
reassembled. Each direction keeps the order frames arrived in. The bridge is
store and forward and adds about one frame time, 0.5 ms at 250 kbit/s.

What it does not do:

- It claims no address. Devices see each other's claims across it and
  resolve conflicts as on one bus. A controller does not receive its own
  transmissions, so the bridge also hands every frame it sends on a side to
  that side's other listeners: a `Node` or a candump server on A sees what
  crossed from B, as a device on A's wire does.
- A full transmit queue on the far side drops a frame and counts it
  (`counters()`); one dropped frame of a fast-packet message loses that
  message on the far side.
- Two bridges between the same two buses are a loop, and nothing detects it.
- It does not translate. Bridging J1939 to NMEA 2000 passes J1939 PGNs
  through as they are; mapping them to NMEA 2000 PGNs is a separate job.

## Retransmission

A frame that loses arbitration or is hit by a bus error is sent again until it
gets out. With nothing on the bus to acknowledge it, the first frame is retried
over and over, the transmit queue fills and new frames are refused. Frames
already queued go out when a node answers, so they can be old by then.

## When the bus is silent

`GET /api/v1/n2k` (register it with `espos_n2k_api_register(&receiver)`) is
the answer to "the candump socket connects and nothing arrives", which
otherwise needs a serial cable to diagnose:

```json
{ "present": true, "running": true, "ever_received": true, "idle_s": 0,
  "frames": 89559, "dropped": 0, "errors": 59, "bus_off": 0,
  "last_error": { "flags": 8, "stuff_err": true, ... } }
```

| Reading | Means |
|---|---|
| `running: false` | the driver never came up — pins, or a failed `twai_new_node_onchip` |
| `frames: 0` **and** `errors: 0` | the wire is electrically quiet: unplugged, unpowered, nobody transmitting — or the driver missed the bus, see below |
| `frames: 0`, `errors` climbing | the bus is live and not understood. The flags are symptoms, not proof: `ack_err` alone (no node acknowledged the frame) usually means nothing else is listening; repeated `stuff_err`/`form_err` point at a bitrate or wiring mismatch |
| `dropped` climbing | frames arrive faster than they are consumed; raise `CONFIG_ESPOS_N2K_RX_QUEUE_DEPTH` |

**A bus connected after boot is not picked up until the device restarts.** A
device powered before its network stays deaf, and does not recover on its own
however long you wait. Whether that is IDF's TWAI driver or this component's
`start()` path is unproven; the evidence is in
[#15](https://github.com/signalk-espOS/espOS/issues/15).

This is the common case rather than an edge one: a device is routinely powered
before the network it listens to. **So on a silent bus, restart the device
before reaching for a multimeter** — and note that nothing raises an alarm for
it, deliberately, because a firmware may legitimately run with no N2K at all.

## Consuming the stream

The server advertises `_sensesp-n2k._tcp` over mDNS with
`format=candump3`, which SignalK's `n2k-ip-gateway-canboatjs` source
browses for. From a laptop the raw stream is readable directly:

```sh
nc <device> 2599
```

**The service type and the `model` TXT tag still say `sensesp-n2k`.**
They are on the wire and existing clients already browse for them;
renaming would make every deployed gateway invisible to every deployed
client, which is not worth tidiness.

## Migrating from the `driver/twai.h` version

* `TwaiMessage` is now `CanMessage`; `espos_n2k/twai_message.h` still
  defines the old name as an alias, so code that only *names* the type is
  unaffected. Code that reaches inside it is not: `identifier` →&nbsp;`id`,
  `data_length_code` →&nbsp;`dlc`, `extd` →&nbsp;`extended`, `rtr`
  →&nbsp;`remote`. The driver-only flags (`ss`, `self`, `dlc_non_comp`) are
  gone — they were a union's worth of bits nothing here ever set meaningfully.
* `TwaiTransmitter` no longer runs a task or a queue of its own: esp_twai
  queues internally, so `set()` hands the frame straight to the driver. It
  is still non-blocking and still drops (and counts) when the queue is full.
  `ever_transmitted()` now means "ever queued".
* Bus-off recovery moved from a poll in the RX loop to the driver's
  state-change callback, so it no longer waits for a receive timeout.

## Callbacks

`TwaiReceiver::add_listener()` takes a plain `std::function`, called on the
receiver's own task for every frame, after the listeners added before it. It
returns a handle for `remove_listener()`, which returns only once the
listener is not running and will not run again, so what it captured can then
be destroyed. Do not do slow work in a listener and do not touch UI state
directly — copy what you need and hand it to the task that owns it: every
other listener on the bus waits behind yours. Do not add or remove listeners
from inside one.

`set_on_frame()`, the single-callback API this class had before, still
works: it replaces the listener the previous `set_on_frame()` installed and
leaves the others alone. Before, it replaced the candump server's callback
too, which is why a firmware could not run its own NMEA 2000 code and the
server on one bus.

The predecessor to this component inherited a SensESP observable base class
for the same job; the callback is the whole reason this code no longer needs
SensESP at all.

## The device as an NMEA 2000 node

Everything above is a bridge: frames go through with whatever source address
they carry, and the NMEA 2000 identity belongs to whatever drives the bridge
(canboatjs on the Signal K side). A device that transmits *as itself* — a
switch bank an MFD can switch, a sensor that shows up in the MFD's device
list — has to be a node: a NAME, the ISO address claim and its contest,
answers to ISO requests, product information, the PGN lists, a heartbeat and
the device and system instances.

`espos_n2k::Node` (`espos_n2k/node.h`, built with `CONFIG_ESPOS_N2K_NODE=y`)
is that node. The protocol is Timo Lappalainen's
[NMEA2000](https://github.com/ttlappalainen/NMEA2000) library (MIT), vendored
under `components/espos_n2k/third_party/NMEA2000/`; `Node` gives it the
receiver and transmitter, a task of its own, the settings and the stored
address.

```cpp
#include "espos_n2k/node.h"
#include "N2kMessages.h"

static espos_n2k::TwaiReceiver rx({.tx_pin = GPIO_NUM_20, .rx_pin = GPIO_NUM_21});
static espos_n2k::TwaiTransmitter tx;
rx.start();
tx.start();

static const unsigned long kTx[] = {127501, 0}, kRx[] = {127502, 0};
espos_n2k::NodeConfig cfg;
cfg.device_class = 30;        // Electrical Distribution
cfg.device_function = 140;    // Load Controller
cfg.model_id = "My switch bank";
cfg.transmit_pgns = kTx;
cfg.receive_pgns = kRx;
static espos_n2k::Node node(&rx, &tx, cfg);

node.add_listener([](const tN2kMsg& msg) {   // on the node task
  if (msg.PGN == 127502) { /* ParseN2kSwitchbankControl(...) */ }
});
ESP_ERROR_CHECK(node.start());                // after espos_start()

tN2kMsg msg;
SetN2kBinaryStatus(msg, node.device_instance(), status);
node.send(msg);                               // from any task
```

[`n2k_switch_bank`](https://github.com/signalk-espOS/espOS/tree/main/components/espos_n2k/examples/n2k_switch_bank)
is the whole of it: eight channels on PGN 127501/127502, with the candump
server on the same bus.

What `Node` does and what it leaves to you:

| | |
|---|---|
| **NAME** | Device class and function, manufacturer code (2046 by default, the code for uncertified devices), industry group from `NodeConfig`; the 21-bit unique number from the base MAC unless `NodeConfig::unique_number` says otherwise. |
| **Address** | Claims `NodeConfig::preferred_address` on first boot, then whatever it held last (stored in NVS, namespace `espos_n2k`). A node with a higher-priority NAME wins the address; the library moves on to a free one, and `address()` follows. |
| **Instances** | `n2k.device_instance` and `n2k.system_instance` (settings, below). An MFD that sets them through a group function changes the settings too, so the value survives a reboot and shows in the web UI. A change from either side is announced with a fresh address claim. |
| **Product information** | `model_id`, `model_version`, `product_code` and the load equivalency from `NodeConfig`; the software version is the app's (`esp_app_desc_t::version`), the serial code the base MAC. |
| **Answers** | ISO requests for the address claim, product and configuration information and the PGN lists, the heartbeat (60 s), and the group functions for them. |
| **Your PGNs** | `send()` from any task: it queues (`CONFIG_ESPOS_N2K_NODE_TX_QUEUE`) and the node task sends once the address is held. Listeners receive messages assembled, a fast-packet PGN once and whole — for the PGNs the library knows as fast packets; others go to `library().ExtendFastPacketMessages()` before `start()`. `N2kMessages.h` has encoders and decoders for most standard PGNs. |

It costs about 28 KB of flash over a bridge-only build (`libespos_n2k.a`
is 8.8 KB in `n2k_candump` and 36.8 KB in `n2k_switch_bank`, esp32s3) and,
by estimate, about 13 KB of RAM: the node task's 4 KB stack, the frame and
send queues (3 KB), 12 fast-packet assembly buffers (3 KB,
`CONFIG_ESPOS_N2K_NODE_FAST_PACKETS`) and the library's other buffers. Off, none of it is compiled and
the settings page does not appear.

Settings, namespace `n2k` (the "NMEA 2000" page; only with the node built):

| Key | Default | |
|---|---|---|
| `device_instance` | 0 | tells this device from others of the same type (0–255) |
| `system_instance` | 0 | which of several separate systems on one bus (0–15) |

### Several devices on one bus

A physical device sometimes has to look like several N2K devices: three tank
senders in one enclosure, or a bank of channels with independent identities.
`espos_n2k::MultiNode` (`espos_n2k/multi_node.h`) is the multi-device
counterpart of `Node`. It shares one receiver, transmitter and task, but
claims a NAME, product information and PGN lists for each `DeviceConfig`.
Device `i` first claims `preferred_address + i`. A device with a
higher-priority NAME can win that address; the library then moves the
device to a free one, so the addresses need not stay consecutive.
`address(i)` returns the source a device uses now. While a contest is
still open that can be a candidate the claim has not settled yet, and it
is 254 while the device has no address.

```cpp
#include "espos_n2k/multi_node.h"
#include "N2kMessages.h"

static const unsigned long kTx[] = {127505, 0};
static const espos_n2k::DeviceConfig kDevices[] = {
    {.device_class = 75, .device_function = 150,
     .unique_number = 2093736, .device_instance = 0,
     .model_id = "Starboard Blackwater", .model_version = "1.0.0",
     .serial_code = "8", .product_code = 104, .load_equivalency = 0xff,
     .transmit_pgns = kTx},
    {.device_class = 75, .device_function = 150,
     .unique_number = 2093745, .device_instance = 1,
     .model_id = "Starboard Aft Freshwater", .model_version = "1.0.0",
     .serial_code = "5", .product_code = 104, .load_equivalency = 0xff,
     .transmit_pgns = kTx},
};
static const espos_n2k::MultiNodeConfig kMulti{
    .devices = kDevices, .device_count = 2, .preferred_address = 85};
static espos_n2k::MultiNode multi(&rx, &tx, kMulti);
ESP_ERROR_CHECK(multi.start());

tN2kMsg msg;
SetN2kFluidLevel(msg, /*instance=*/0, N2kft_BlackWater,
                 /*level percent=*/50.0, /*capacity litres=*/80.0);
multi.send(0, msg);          // device 0, source 85 unless it lost it (address(0))
```

Unlike `Node`, `MultiNode` does not persist addresses or expose the settings
page; the identities are fixed by the firmware. It has no listener API,
and the stock NMEA2000 library has no per-device configuration
information, so installation descriptions are left at the library default.

### Node and bridge on one bus

A node and a candump server can share the receiver and transmitter: two
logical devices on one physical interface, which NMEA 2000 allows. The node's
frames carry its own address; the server's clients send with whatever address
*their* node claimed (canboatjs's, typically). The one combination that must
not happen is a client frame with the node's address — on the wire it is the
node speaking. So:

```cpp
static espos_n2k::CandumpTcpServer server(&rx, &tx, {});
server.set_tx_filter(node.tx_filter());   // before start()
server.start();
```

drops those frames and counts them (`tx_filtered()`). Address claims are the
exception and always pass: a client's claim for the node's address is a
contest, settled by NAME like any other.

That only works if each side sees the other, and CAN does not echo a node's
frames back to it: the controller never reports what this device itself
sends. So both directions are looped back to the receiver's other listeners
(`TwaiReceiver::loopback()`), the way Linux socketcan loops local frames back.
The node sees the frames candump clients send — their address claims above
all — and candump clients see the node's PGNs, so signalk-server reading this
device sees the node like any other device on the bus.

## Signal K values without a server

A panel that reads its values from a Signal K server shows nothing when the
server is gone, even while the values are still on the bus. With the node
built, `espos_n2k::to_signalk()` (`espos_n2k/signalk_values.h`) turns the
messages the node receives into Signal K values, so the panel can carry on
until the server is back:

```cpp
#include "espos_n2k/signalk_values.h"

node.add_listener([](const tN2kMsg& msg) {   // on the node task
  espos_n2k::to_signalk(msg, [](const char* path, double value) {
    // copy what you need and hand it to your own task
  });
});
```

The paths are the ones signalk-server's n2k-signalk gives the same messages,
so a layout bound to the server's paths needs no second set. The list is
short on purpose, the values a helm needs when the server is down; decoding
the bus stays the server's job.

| PGN | Paths | Units |
|---|---|---|
| 127501 Binary Switch Bank Status | `electrical.switches.bank.<i>.<n>.state` | 1 on, 0 off |
| 127505 Fluid Level | `tanks.<type>.<i>.currentLevel`, `.capacity` | ratio, m³ |
| 127488 Engine Parameters, Rapid | `propulsion.<id>.revolutions`, `.boostPressure`, `.drive.trimState` | Hz, Pa, ratio |
| 127489 Engine Parameters, Dynamic | `propulsion.<id>.temperature`, `.oilTemperature`, `.oilPressure`, `.coolantPressure`, `.fuel.pressure`, `.fuel.rate`, `.alternatorVoltage`, `.runTime`, `.engineLoad`, `.engineTorque` | K, Pa, m³/s, V, s, ratio |
| 127506 DC Detailed Status | `electrical.batteries.<i>.capacity.stateOfCharge`, `.stateOfHealth`, `.timeRemaining` | ratio, s |
| 127508 Battery Status | `electrical.batteries.<i>.voltage`, `.current`, `.temperature` | V, A, K |

`<id>` is `port` for engine instance 0, `starboard` for 1 and the number
above that; `<type>` is `fuel`, `freshWater`, `wasteWater`, `liveWell`,
`lubrication` or `blackWater`. Where they differ from n2k-signalk 4.7:

- a field the sender marks not available, in error or out of range gives no
  value, where n2k-signalk sometimes sends `null`, 0 or the raw code;
- a switch channel in error gives no state (n2k-signalk reports it as off);
- coolant and fuel pressure are in Pa; n2k-signalk multiplies both by 1000
  a second time;
- a tank type n2k-signalk has no name for gives no value, where it builds
  `tanks.undefined.…`.

The host tests (`test_signalk_values.cpp`) hold canboatjs's encoding of each
message and what n2k-signalk makes of it.

## Switching without a server

Sending a switch command needs an address on the bus, which is the node's.
`espos_n2k::SwitchBanks` (`espos_n2k/switch_banks.h`) learns which device
reports which bank and builds the commands:

```cpp
#include "espos_n2k/switch_banks.h"

static espos_n2k::SwitchBanks banks;
node.add_listener([](const tN2kMsg& msg) { banks.observe(msg, now_ms()); });

tN2kMsg out[espos_n2k::SwitchBanks::kMaxCommands];
const size_t n = banks.commands(/*bank=*/3, /*channel=*/4, /*on=*/true, now_ms(), out);
for (size_t i = 0; i < n; ++i) node.send(out[i]);

tN2kMsg req;   // every second or so, so a Maretron bank is known after a reboot
if (banks.take_claim_request(now_ms(), &req)) node.send(req);
```

Vendors disagree on the command. The standard one is PGN 127502 Switch Bank
Control, broadcast, and Yacht Devices' YDCC-04 takes it. Maretron's DCR100
ignores 127502: it wants an NMEA Command (PGN 126208, addressed to the
device) that writes the channel's indicator field in 127501
([Maretron](https://www.maretron.com/wp-content/phpkbv96/print.php?id=587)).
`commands()` gives 127502 always and adds the 126208 command for each
device reporting the bank that claimed its address with Maretron's
manufacturer code (137), as signalk-n2k-switching does with its Maretron
option. Until that claim is seen the bank gets 127502 alone, and
`take_claim_request()` asks the device for it, again after 10 s without an
answer. A bank two devices report (a relay module and a keypad showing its
state) keeps both, and a device not heard for a minute is not commanded: it
has left the bus or moved to an address another device may now hold.

Nothing here changes a switch's state: the device's next 127501 does. A
Maretron device acknowledges the command with a 126208 Acknowledge, and some
send the new 127501 only at their next period, so allow a few seconds before
calling a command lost.

The node lists what it sends and receives (`NodeConfig::transmit_pgns`,
`receive_pgns`): 127502 and 126208 out, 127501 and the PGNs above in.
