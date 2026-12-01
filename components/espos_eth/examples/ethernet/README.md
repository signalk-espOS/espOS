# ethernet

An espOS device on a cable. The whole firmware is `espos_start()`:
`espos_eth` brings up the chip's internal EMAC and the RMII PHY, DHCP hands
out an address, and `espos_net` routes SignalK, OTA, the web UI and mDNS over
the cable.

Built for the **Waveshare ESP32-P4-WIFI6-POE-ETH**, where one PoE cable is
both power and network, and where IDF's ESP32-P4 EMAC defaults already are
the board's wiring (MDC 31, MDIO 52, RMII clock in on GPIO 50). The things
that vary per board — the PHY's MDIO address, its reset GPIO and, on some
boards, a GPIO that powers it — are Kconfig, defaulting to this board's `1`,
`51` and none. Details: [docs/net.md](../../../../docs/net.md), "Wired Ethernet".

On an **ESP32** the example builds for the **Aptinex IsolPoE ESP32 ProDev
Kit**: `sdkconfig.defaults.esp32` sets its LAN8720's address `1` and its power
GPIO `17`, which switches on the PHY's oscillator. Its PoE supply is isolated,
so the warning below does not apply to it either: it ran with USB and PoE
connected at the same time.

On an **ESP32-S3** the example builds for the **Waveshare
ESP32-S3-ETH-8DI-8RO-C** instead. The S3 has no EMAC, so
`sdkconfig.defaults.esp32s3` selects the board's W5500 on SPI, whose pins are
the defaults in menu "espOS Ethernet". That board takes power from its own
supply (7 to 36 V, or USB-C) rather than PoE, so the warning below does
not apply to it.

## WiFi is off

`sdkconfig.defaults` sets `CONFIG_ESPOS_WIFI=n`, which is what makes this an
Ethernet device rather than a WiFi device that happens to have a port: no
station, no setup portal. You configure it over the cable, at its DHCP address
or `<hostname>.local`.

Turn WiFi back on and both transports run; the route still goes over the cable
whenever it has a link, and falls back to the station when it does not.

## Power the board one way at a time

**Do not connect USB to the Waveshare PoE board while it is powered over PoE.**
Flash it over USB with the network cable unplugged, then unplug USB before
connecting PoE. That also means you cannot watch the serial console while the
board is on the network — which is why the example logs where it can be found,
and why the checks below are all over the network.

## Checking it

With the board on the network (the PoE board on PoE, the ESP32-S3 board on
its own supply or USB-C) and a DHCP server there:

1. **Find it.** `avahi-browse -rt _espos._tcp` (or your router's lease table).
2. **Confirm the route is the cable:**
   ```sh
   curl http://<address>/api/v1/net/status
   ```
   `iface` is `"eth"`, `ip` is the leased address, `rssi` is `null`.
3. **Open the web UI** at `http://<address>/`, and its log page: the example
   logs `on the cable as <address>` when the route arrives.

If `/api/v1/net/status` never answers, the device has no address. The two
likely causes fail the same quiet way: wiring that does not match the settings
(a PHY address, reset or power GPIO, or the W5500's SPI pins; the start log
names them), or no DHCP server on that network.
