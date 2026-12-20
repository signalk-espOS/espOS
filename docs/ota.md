# Updates over the air (`espos_ota`)

`espos_ota` installs new firmware over the network. It only takes images
signed with the key the device trusts, and it goes back to the old firmware
if the new one doesn't come up properly.

## What happens

1. **Finding an update.** Either someone gives the device a URL
   (`POST /api/v1/ota {"url": …}`, or **From a URL** on the OTA page), or
   the device reads a **manifest** (`ota.manifest_url` and `ota.channel`).
   While `ota.auto_check` is on, it checks the manifest once the network is
   up and at least 20 s have passed since boot
   (`CONFIG_ESPOS_OTA_BOOT_CHECK_DELAY_S`), then every `ota.check_h` hours.
   A newer build for the device's target, channel and app shows up as
   *available*. With `ota.auto_install` it installs at
   once; otherwise someone presses **Install**.
2. **Download and check.** `esp_https_ota` writes the image into the other
   app slot. Before writing, it checks the header: the image must be an
   ESP-IDF app with the same `project_name` as the running one, so an
   `espos` device won't take a `myotherapp` image. At the end it checks the
   image's SHA-256 and its **RSA-3072 signature**
   (`CONFIG_SECURE_SIGNED_ON_UPDATE_NO_SECURE_BOOT`) against the public key
   built into the running firmware. Anything else is rejected with
   `image rejected: bad signature or corrupt`, and nothing changes.
   While the image downloads, Bluetooth scanning pauses and the Signal K
   client starts no new requests (`ESPOS_EVENT_UPDATE_STARTED` /
   `_FINISHED`); both resume if the install fails.
3. **Restart.** About 1.5 s after the status says `ready`, the device
   restarts into the new slot.
4. **Keep it or go back.** The new image starts as `pending_verify`
   (`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`). It marks itself good as soon
   as the network is up, on WiFi or Ethernet.
   * **WiFi without a network:** when WiFi has no network configured, or
     its station is switched off (`wifi.sta_enabled = false`), the image
     marks itself good after 60 s instead
     (`CONFIG_ESPOS_OTA_NO_STA_GRACE_S`, which must stay below
     `ota.confirm_tmo_s`). Such a device may never get a network, and its
     setup network ([the portal](wifi.md#portal-softap-provisioning)) still
     can take the next update.
     A network WiFi leaves out while it fails to read its BSSID pin
     (`pin_unread` in the WiFi status) still counts as configured, so an
     image that cannot load it rolls back like one that cannot reach it.
   * **No WiFi in the firmware:** a firmware built with
     `CONFIG_ESPOS_WIFI=n`, such as an Ethernet-only device, has no setup
     network to fall back on and gets no grace. It keeps the image only once
     the network is up.
   * If it crashes before that, the bootloader starts the old slot at the
     next reset.
   * If it runs but can't reach the network within `ota.confirm_tmo_s`
     (600 s by default), it marks itself bad and restarts into the old slot.
   * `POST /api/v1/ota/confirm` keeps it by hand, and
     `POST /api/v1/ota/rollback` goes back on purpose.

   The status shows `running.rolled_back` when the other slot holds an image
   that failed.

Plain `http://` sources are allowed (`CONFIG_ESP_HTTPS_OTA_ALLOW_HTTP`),
because the signature protects the image, not the connection. `https://`
uses the ESP-IDF certificate bundle, and `ota.allow_insecure` skips the
certificate check for a boat server with a self-signed certificate.

## Safeboot: 4 MB with a recovery

A firmware that has outgrown the two 1728 KB slots of `partitions/4mb.csv`
can still update over the air on a 4 MB board with
`partitions/4mb-safeboot.csv`. It has one large app slot (`ota_0`, 2112 KB)
and a small recovery app in the `factory` slot (1344 KB), the idea of
[Tasmota's Safeboot](https://tasmota.github.io/docs/Safeboot/) (espOS #406).

1. **Handing over.** The app cannot write the slot it runs from. When an
   install starts, from a URL, a manifest or `auto_install`, it stores the
   URL, its own project name and `ota.allow_insecure` in NVS (namespace
   `espos_ota_rc`), marks the factory slot for the next boot and restarts.
   The status says `ready` first, as on any install. Nothing is erased yet.
2. **Installing.** The recovery joins the network with the app's own
   settings, which are in the same NVS. It is built for WiFi: a board that
   reaches the network only over Ethernet needs the recovery built with
   `espos_eth` and the same settings (`-DESPOS_RECOVERY_COMPONENTS=espos_eth
   -DESPOS_EXTRA_SDKCONFIG_DEFAULTS=<the board's defaults file>`; the
   release workflow does both when the app links `espos_eth`). It then installs the image into
   `ota_0` with the same checks as any update: project name, SHA-256 and
   signature. It does that only for the app's project, never for itself.
   On success it deletes the job and restarts into the app.
3. **Keep it or go back.** The new app starts `pending_verify` and confirms
   itself as above. If it does not, the bootloader starts the recovery
   again, not an older app: there is none. When the app rolled back only
   because it reached no network within `ota.confirm_tmo_s` (the router
   was off), the recovery boots it again as soon as the recovery itself is
   online, up to three times in a row (`ESPOS_OTA_OFFLINE_RETRIES`); the
   count resets when the app confirms or another one installs. Each of
   those boots counts before it starts, so a retried app that crashes
   instead of timing out uses up a try just the same, and is booted again
   while tries are left. After the third, or after a crash on a first boot
   that never reached the timeout, the recovery stays and waits for an
   install.
4. **When an install fails.** The recovery tries again after 30 s, 2 min,
   10 min and 30 min, five attempts in all (`ESPOS_OTA_HANDOFF_TRIES`).
   Then, if the app in `ota_0` is still intact (the download failed before
   the slot was erased, as with a missing file or an unreachable server),
   it boots that app, which will not install the same build again by
   itself (the same URL and manifest version; a later version at the same
   URL still installs): only an install by hand retries it. If the slot is no longer intact, the
   recovery waits for an install by hand: the web UI and
   `POST /api/v1/ota {"url"}` work in the recovery as in the app. A
   successful install clears the job, whichever URL it came from. A
   recovery that finds no network for 10 minutes
   (`ESPOS_OTA_RECOVERY_OFFLINE_S`) while the app is still intact boots the
   app the same way. A reset in the recovery waits out the delay again.
5. **No job.** A recovery with no job and an app in `ota_0` that the
   bootloader has not given up on boots the app. After an app failed its
   first boot, the recovery stays (but see 3).
6. **An old recovery.** The recovery is flashed once and never updated
   over the air. If a later espOS changes the hand-off record
   (`ESPOS_OTA_HANDOFF_VERSION`), the recovery cannot read it and boots the
   app straight back. The app then reports `the recovery is too old for
   this firmware's updates` and does not hand that build over again by
   itself. Flash the board over USB once to get the new recovery.
   The same goes for what the recovery itself does: the offline retries
   of step 3 and their reset after an install come with espOS 0.41.0, so
   a board flashed with an older recovery keeps waiting for an install
   after an offline rollback until it is flashed over USB with the merged
   `-4mb-safeboot` image of a newer release.
   A build confirmed on the OTA page goes over with its version in an NVS
   key of its own beside the record, so the record keeps its format. A
   recovery from espOS 0.45 on refuses an image of another version when it
   retries the job. The app reads the image's version from its first bytes
   before it hands over, but an older recovery installs whatever the URL
   serves when it downloads, on its first attempt or on any retry after
   one failed, so a file replaced behind the URL until then still
   installs. Only a recovery flashed over USB from espOS 0.45 on holds
   those attempts to the confirmed version. An install asked for by hand
   in the recovery is not held to the job's version. The app reads the
   version over https the way the recovery fetches the image: unverified
   when it has no certificate bundle, updates are signed and the build
   allows esp-tls to skip the server check
   (`CONFIG_ESP_TLS_SKIP_SERVER_CERT_VERIFY`, set in the recovery's own
   build). An app without either needs `ota.allow_insecure` or an http
   URL for such an install. Since the app reads the image first, an image
   server that does not answer fails a confirmed install at once, before
   anything is handed over: ask again once it answers. The version inside
   the image must match the manifest's version for the build (only a
   leading `v` aside), so a publisher whose manifest labels a build
   differently from the image it serves must align the two.

The price is the second app. A failed update leaves the device in the
recovery, reachable and waiting for the next install, but without its app
until one succeeds. With two slots it would have gone straight back to the
previous app. Use `4mb.csv` wherever the firmware fits it. For the same
reason there is no rollback: `POST /api/v1/ota/rollback` answers
`409 no_rollback`, because the other slot holds the recovery.

The status shows the layout (`running.layout`: `ab`, `safeboot_app`,
`safeboot_recovery` or `single`), and in the recovery a `recovery` object
with the app's project, the job's URL and its attempts
([REST API](rest-api.md)). The recovery never installs on its own from a
manifest (`ota.auto_install` is ignored there): an app that failed would be
offered again as newer and installed again, erasing the slot each time.

**The recovery app** is `components/espos_ota/recovery`, plain
`espos_start()` without Signal K. A firmware project builds it once per
chip and signs it with **its own** key, because the recovery checks every
image against the key it is signed with:

```sh
cd espos/components/espos_ota/recovery
idf.py -DIDF_TARGET=esp32c6 -DESPOS_RECOVERY_SIGNING_KEY=$PWD/../../../../secure_boot_signing_key.pem build
```

Measured with IDF 6.1.1: 1.07 MB on an ESP32, 1.19 MB on an ESP32-C6. Most
of it is WiFi, TLS, the web server and mDNS, so it cannot get much smaller.
It is built without the certificate bundle (64 KB) and fetches `https://`
images without checking the server. That is safe for an image, because the
signature decides whether it is accepted for boot. A rejected image may
already have overwritten `ota_0` by then, which is why a failed install can
leave the device in the recovery. The recovery never fetches a
manifest, which is the one thing a certificate would protect. Only the
handed-over URL is fetched that way: an `https://` URL entered by hand in
the recovery needs `ota.allow_insecure`, or use `http://`.

A board gets this layout only by a USB flash with the recovery in `factory`
and the app in `ota_0`. An OTA never changes the partition table. The
release workflow builds that image: a `flash_tables` entry `4mb-safeboot`
builds the recovery from the project's `espos/` submodule, signs it with
the release key and ships `<name>-<tag>-merged-4mb-safeboot.bin`
([Releasing](releasing.md#one-image-per-flash-size)). Flash a
safeboot board with that merged image or with esptool, not with `idf.py flash`
in the app's project: ESP-IDF writes the app to the first app slot, which is
`factory`, so the app would land where the recovery belongs. With esptool,
the recovery goes to 0x40000 and the app to 0x190000, after the bootloader,
the partition table and the app's `storage` image. Restoring the app by
hand after it failed its first boot also needs `otadata` erased
(`esptool.py erase_region 0x29000 0x2000`), or its old INVALID mark keeps
the recovery from booting it; NVS, and with it the configuration, stays.
ESP-IDF's size check
only warns when the app outgrows `factory`, as it may, and fails only when
it outgrows `ota_0` too.

## Signing key

Don't confuse it with `httpd.api_key`. That is the password for the REST API
([REST API](rest-api.md)), which signalk-espos-manager calls the "fleet API
key". It guards the web API and the web UI login ([Web UI](ui.md)), and you
can change it any time. The signing key decides which firmware a device will
install, and losing it means reflashing every device over USB. With hardware
Secure Boot the keys in eFuse decide instead (see below), and then even a USB
flash has to be signed with one of them.

Who holds which key:

* A developer's own build is signed with a key made in their checkout, so
  only devices they flashed from that checkout accept their updates.
* A published release is signed by the project's owner, with a key kept as a
  CI secret.
* The firmware registry neither signs nor checks images. It records a
  project's key fingerprint (`signingKeyId`) when the project gives one.
  When both that and the device's `running.key_fp` are known, a fleet manager
  can tell before downloading that a device without hardware Secure Boot
  would refuse the update. If either is missing, it can't.

`sdkconfig.d/espos.defaults` turns on *Require signed app images* with the
RSA scheme, and every build is signed with `secure_boot_signing_key.pem` in
the project folder. That file is **git-ignored and never committed**. When
it is missing, `espos_project_prologue()` makes a *development* key
(`espsecure generate_signing_key --version 2 --scheme rsa3072`) and warns
about it, so a fresh checkout builds. But a device flashed with a
development-key build only accepts updates signed with that same key.

**Every project folder gets its own key**, because the key lives next to the
project and is made when it is missing. espOS's own tree is one project, each
example under `components/*/examples/` is another, and so is every firmware
built on espOS. Build the same application in two folders and you get two
keys, and a device flashed from one refuses images from the other:

```
E (21719384) esp_image: Secure boot signature verification failed
W (21719545) esp_image: image valid, signature bad
E (21719546) esp_ota_ops: New image failed verification
E (21719547) espos_ota: install failed: image rejected: bad signature or
                        corrupt (ESP_ERR_OTA_VALIDATE_FAILED)
```

The device is doing its job: it refuses an image it wasn't told to trust.
But "signature bad" doesn't say which key it wanted. To find out, check the
image against the key you signed with:

```sh
espsecure verify-signature --version 2 --keyfile <key>.pem <image>.bin
```

Without the key file, `GET /api/v1/ota/status` names the key too.
`running.key_fp` is the first 16 hex characters of the SHA-256 digest of the
public key in the running image's first signature block. It is `null` when
the image has no signature, and also when signed updates are off, the scheme
isn't RSA or ECDSA v2, or an original ESP32 is below revision 3. An image
signed with more than one key, during a key change, reports the first. It is the same digest `espsecure` prints, so you can
compare it with an image or a key without a device:

```sh
espsecure signature-info-v2 <image>.bin          # "Public key digest for block 0: …"
espsecure digest-sbv2-public-key --keyfile <key>.pem -o digest.bin
od -An -tx1 digest.bin | tr -d ' \n' | cut -c1-16    # the digest file is raw bytes
```

The registry's `signingKeyId` uses the same fingerprint, so a fleet manager
can see before sending an update that it will be refused. That holds for
signed apps without hardware Secure Boot, where the running image's first
signature block is the key updates are checked against. With hardware
Secure Boot the keys in eFuse decide, and `key_fp` only names the key the
running image was signed with.

The fix is to name the key instead of letting each folder make one up. That
is what `SIGNING_KEY` below is for.

For anything you ship:

```sh
espsecure generate_signing_key --version 2 --scheme rsa3072 secure_boot_signing_key.pem
# keep it outside the repo (password manager, CI secret) and copy it in for release builds
```

Or leave it where it is and name it:
`espos_project_prologue(... SIGNING_KEY /path/to/key.pem)`. The prologue
passes that path to ESP-IDF's signing step (`CONFIG_SECURE_BOOT_SIGNING_KEY`,
through a generated defaults file) and never makes a key there. If the named
key is missing, the build stops. Defaults only reach a fresh `sdkconfig`, so
if an existing one names a different key, the configure step stops too and
explains why; otherwise it would keep signing with the old key.

Every device that should take your updates must have been flashed over USB
at least once with a build carrying your key's public half. To change keys,
ship one update signed with the *old* key that already contains the *new*
public key. The original ESP32 needs chip revision 3 or later for the RSA
scheme (`sdkconfig.d/espos.defaults.esp32` sets `ESP32_REV_MIN_3`).

This is *signed apps without Secure Boot*. It protects against tampering
over the network, not against someone with the USB port. Hardware Secure
Boot and flash encryption are decisions for the release overlay
([Security](security.md)).

### Swapping the key

ESP-IDF only re-signs when the unsigned binary changes. So if you replace
`secure_boot_signing_key.pem` and rebuild, the build **keeps the old
signature**: no source changed, nothing re-links, and the log looks normal.
The root `CMakeLists.txt` takes a fingerprint of the key and forces a re-link
when it changes, so espOS handles this. If you copy that block into your own
project, copy the fingerprint part with it. Before flashing anything you
can't recover over the air, check it:

```sh
espsecure verify-signature --version 2 --keyfile <key>.pem build/<app>.bin
```

### Releasing, and forking

Every project built on espOS inherits signing, so this applies to them and
to anyone who forks one.

Ordinary builds need nothing. The development key is made automatically, so
pushes and pull requests build on a fork unchanged. **Publishing a release
is where you decide**, because that file is what other people install.

- **You run devices that take updates over the air.** Make a key, keep it,
  and give it to CI as a secret:

  ```sh
  espsecure generate-signing-key --version 2 --scheme rsa3072 signing_key.pem
  gh secret set <APP>_SIGNING_KEY_PEM < signing_key.pem
  ```

  If you lose that file, no device already flashed can ever take another
  update. It is the one thing worth backing up.

- **You just want a binary people can flash.** Release without a key, and
  say so in the release. Set the repository *variable*
  `ESPOS_ALLOW_UNSIGNED_RELEASE=true`, which `build-firmware.yml` and
  `release-firmware.yml` read. Your own workflow may use its own name, as the
  cockpit's `COCKPIT_ALLOW_UNSIGNED_RELEASE` does. The build then uses a
  throwaway key, and the release notes say USB only. Devices flashed from it
  refuse every update over the air, including later releases from the same
  fork.

When neither is set, a release workflow should **fail**, not quietly fall
back to a throwaway key. That fallback makes a release that installs fine
and then refuses every future update, and you only find out on the device,
long after CI went green.

There is deliberately **no committed default key**. A private key in a
public repository is a key everyone has, and a device trusting it would take
firmware signed by anyone. And if the safe path were opt-in, most forks
would ship that shared key without noticing.

## Manifest format (`schema: 1`)

```json
{
  "schema": 1,
  "app": "espos",
  "builds": [
    {"version": "0.6.1", "target": "esp32p4", "channel": "stable",
     "url": "espos-esp32p4-0.6.1.bin", "size": 1314816,
     "sha256": "…hex…", "notes": "M6", "date": "2026-08-18"},
    {"version": "0.7.0-beta.1", "target": "esp32p4", "channel": "beta",
     "url": "https://fw.example.org/espos/espos-esp32p4-0.7.0-beta.1.bin"}
  ]
}
```

* `schema` must be 1 when present; any other number rejects the manifest.
* `app` is optional, at the top or per build. When present it must equal
  the device's project name.
* Each build needs `version`, `target` and `url`. `target` is the ESP-IDF
  target name, compared exactly with the device's own (CI builds `esp32
  esp32s3 esp32c3 esp32c5 esp32c6 esp32p4`). `url` is absolute, or relative
  to the manifest's URL. A build without all three as strings is skipped,
  not reported.
* `channel` defaults to `stable`. `size`, `sha256`, `notes` and `date` are
  for information only; `sha256` isn't what protects the image, the
  signature is.
* The device picks the **highest version** among the builds that match its
  target, channel and app, and offers it when it is strictly newer than the
  running version. Versions compare as dotted numbers, and a `-prerelease`
  suffix sorts below the release (`1.2.10 > 1.2.9`, `1.0.0-beta.1 < 1.0.0`).
  Anything that doesn't parse compares as plain text. The running version is
  `version.txt` in the project folder (`PROJECT_VER`).
* The content type doesn't matter, but the manifest must be 16 KiB or less.

A boat-side update service only has to serve this file and the images;
static hosting is enough, and nothing in espOS ties it to one host. This is
the "firmware distribution service" the original plan left for later.

## Settings (`ota` namespace)

| Key | Default |
|---|---|
| `manifest_src` | `url` |
| `manifest_url` | |
| `manifest_path` | `/plugins/signalk-espos-updates/manifest.json` |
| `channel` | `stable` |
| `auto_check` | on |
| `check_h` | 24 |
| `auto_install` | off |
| `allow_insecure` | off |
| `confirm_tmo_s` | 600 |

### Finding updates through the Signal K server

With `manifest_src = "signalk"`, the device builds the manifest URL from the
server it is already connected to, by adding `manifest_path` to the server's
address.

That way **nothing has to be typed in per device**. A new device that finds
its server also finds its updates, and a server that moves doesn't leave
devices pointing at a URL that no longer works. It needs a plugin on the
server that serves a manifest at that path.

Two failures are reported as they are:

* **No server selected yet.** Normal at boot, before discovery has run.
  While `ota.auto_check` is on, the check runs again as soon as a server is
  selected.
* **This firmware has no Signal K client.** The setting asks for something
  the build can't do. It does *not* fall back to `manifest_url`, because
  quietly checking somewhere other than where you asked is worse than saying
  so.

`espos_sk` is an optional dependency of `espos_ota` for this. A firmware can
do updates without Signal K at all, and requiring it for one convenience
would be the wrong trade.

## API

`GET /api/v1/ota/status`, `POST /api/v1/ota/check`,
`POST /api/v1/ota {"url"?, "expect"?}`, `POST /api/v1/ota/confirm`,
`POST /api/v1/ota/rollback`, and the SSE event `ota`; see
[REST API](rest-api.md).

## Testing

* **Host:** `test/host/espos_ota_test` covers picking a build from a
  manifest, comparing versions and resolving URLs, and the safeboot
  decisions (which layout, when the recovery installs, retries, boots the
  app or stays). `run_test.py OtaSafebootTests` hands an install to the
  simulated recovery, which installs it and boots the app; a bad image
  leaves it in recovery counting attempts, and a manual install clears the
  job. The safeboot path has not run on a device yet.
  `run_test.py OtaTests OtaRollbackTimeoutTests` runs on the simulator: a
  manifest check, an install with progress, rejected images (wrong project,
  bad signature, not an image, 404), a busy device, confirming once
  connected, rollback after the timeout, and rollback by hand.
* **Device** (done on the ESP32-P4 panel, 2026-08-18): flash 0.6.0 over USB.
  Serve `build/espos.bin` from a 0.6.1 build and a manifest with
  `python3 -m http.server`, and set `ota.manifest_url`. Check, see it
  available, install, and the device restarts into `ota_1` and logs
  `new image confirmed (network up)`. `build/espos-unsigned.bin` from the
  same build gives `image rejected`. A build made with
  `idf.py -DESPOS_BROKEN_BUILD=1 build` (it aborts in `app_main`) installs,
  starts, aborts, and the bootloader starts the old slot; the status then
  shows `rolled_back: true, other_version: 0.6.2`.
