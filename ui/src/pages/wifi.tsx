// SPDX-FileCopyrightText: 2026 Dirk Wahrheit
// SPDX-License-Identifier: Apache-2.0
import { Fragment } from "preact";
import { useEffect, useState } from "preact/hooks";
import { ApiFailure, get, put, post, useStore, wifiStore, scanStore, linkStore, errText, type ScanDoc, type ConfigDoc, type PutResult, type WifiStatus } from "../api";
import { Badge, ConfirmButton, Row, Msg, hrefFor, navigate } from "../app";
import { readStoredPin } from "../pin";

const SLOTS = [0, 1, 2, 3] as const;
// 64 hex digits is the key itself, which WPA3 cannot use (espOS #430).
const isKey = (psk: string) => /^[0-9a-fA-F]{64}$/.test(psk);
const wpa3 = (auth: string | undefined) => auth === "wpa3" || auth === "wpa2/wpa3";

export function WifiPage() {
  const wifi = useStore(wifiStore);
  const scan = useStore(scanStore);
  const [cfg, setCfg] = useState<Record<string, unknown> | null>(null);
  const [msg, setMsg] = useState("");
  const [ok, setOk] = useState("");
  const [scanning, setScanning] = useState(false);
  const [join, setJoin] = useState({ ssid: "", psk: "", slot: 0 });
  // Drafts keyed by slot, SSID and BSSID pin: a slot that now holds another network
  // must not show, or save, the password typed for the one before. Each keeps
  // the revision of the refusal it was started for, so a password changed
  // since is not overwritten, while other WiFi settings may change freely.
  const [fix, setFix] = useState<Record<string, { psk: string; rev: string | null }>>({});
  // The draft being saved: not editable until the save is through, since the
  // revision its next text needs comes only with the refusal of this one.
  const [savingFix, setSavingFix] = useState<ReadonlySet<string>>(new Set());
  // A pin typed to replace one WiFi cannot read, per entry like `fix`.
  const [pinFix, setPinFix] = useState<Record<string, string>>({});

  // The revision comes with the config it was taken before: a write that
  // asks for a password unchanged since then is refused once it was changed.
  const [rev, setRev] = useState<string | null>(null);
  const load = (): Promise<boolean> => get<ConfigDoc>("/config?ns=wifi&rev=1").then((d) => {
    const r = (d as Record<string, unknown>)["_rev"];
    setRev(typeof r === "string" ? r : null);
    setCfg(d["wifi"] ?? {});
    return true;
  }, (e: unknown) => { setMsg(errText(e)); return false; });
  useEffect(() => { void load(); void get<ScanDoc>("/wifi/scan").then((d) => scanStore.set(d), () => undefined); }, []);
  useEffect(() => {
    if (!scan || scan.scanning) return;
    if (scanning && scan.failed) setMsg("The scan did not finish. Try again.");
    setScanning(false);
    // Only a new scan document ends the wait, not a change of `scanning`.
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [scan]);
  const link = useStore(linkStore);
  useEffect(() => {
    // The stream does not replay a result sent while it was down: ask for it.
    if (link === "open" && scanning) {
      // A result the stream sends meanwhile is newer than this answer.
      const before = scanStore.value;
      void get<ScanDoc>("/wifi/scan").then((d) => { if (scanStore.value === before) scanStore.set(d); }, (e: unknown) => { setScanning(false); setMsg(errText(e)); });
    }
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [link]);

  async function doScan() {
    setScanning(true); setMsg("");
    try { await post("/wifi/scan"); } catch (e) { setScanning(false); setMsg(errText(e)); }
    // A queued scan ("status": "queued") stays "Scanning…" until its result comes.
  }
  async function save(patch: Record<string, unknown>, done: string, expect?: Record<string, unknown>, expRev?: string | null): Promise<"ok" | "conflict" | "error"> {
    setMsg(""); setOk("");
    try {
      const r = await put<PutResult>("/config", expect ? { wifi: patch, _expect: { ...(expRev ? { _rev: expRev } : {}), wifi: expect } } : { wifi: patch });
      setOk(r.changed.length ? done : "No change.");
      await load();
      return "ok";
    } catch (e) {
      if (e instanceof ApiFailure && e.status === 409) {
        // The refusal's revision comes with the status, which the stream may not
        // have resent; a status the stream sent meanwhile is newer than this answer.
        const before = wifiStore.value;
        const fresh = await get<WifiStatus>("/wifi/status").then((d) => { if (wifiStore.value === before) wifiStore.set(d); return true; }, () => false);
        const loaded = await load();
        setMsg(fresh && loaded
          ? "This network was changed elsewhere since the page loaded; nothing was changed."
          : "This network was changed elsewhere since the page loaded; nothing was changed. Reload the page before trying again.");
        return "conflict";
      }
      setMsg(errText(e));
      return "error";
    }
  }
  function submitJoin(e: Event) {
    e.preventDefault();
    if (!join.ssid) return;
    void save({ [`ssid${join.slot}`]: join.ssid, [`psk${join.slot}`]: join.psk }, `Saved ${join.ssid} in slot ${join.slot + 1}; connecting…`);
    setJoin({ ssid: "", psk: "", slot: join.slot });
  }

  const nets = SLOTS.map((i) => ({ i, ssid: (cfg?.[`ssid${i}`] as string) || "", psk: (cfg?.[`psk${i}`] as string) || "", bssid: (cfg?.[`bssid${i}`] as string) || "" }));
  // As the firmware prints a pin: lower case, two digits an octet.
  // Read by the firmware's rule (wifi_bssid.c); it skips a slot whose pin it cannot read.
  // The firmware's isspace() in the C locale: trim() would also strip a
  // no-break space the firmware refuses as part of the pin.
  const asciiTrim = (b: string) => b.replace(/^[ \t\n\v\f\r]+|[ \t\n\v\f\r]+$/g, "");
  const macKey = (b: string) => { const s = asciiTrim(b); return /^[0-9a-f]{1,2}(:[0-9a-f]{1,2}){5}$/i.test(s) ? s.split(":").map((o) => o.padStart(2, "0")).join(":").toLowerCase() : ""; };
  // The status names only the slot: a pin fixed since, by this page or another,
  // is no longer what WiFi skipped, so the row shows only while the pin here
  // is still one the firmware's rule cannot read.
  // A stored pin as the firmware reads it; one typed here goes through
  // macKey and so is saved in the plain form.
  const pinKey = readStoredPin;
  const pinUnreadable = (b: string) => asciiTrim(b) !== "" && pinKey(b) === "";
  // The status may still describe the entry a newer config row replaced: match all of it.
  const refusedOf = (n: { i: number; ssid: string; bssid: string }) =>
    // Not for a slot whose pin fails to read: the guarded save reads that pin
    // too, so the repair could only fail until the pin reads again.
    wifi?.pin_unread?.includes(n.i)
      ? undefined
      : (wifi?.refused ?? []).find((r) => r.slot === n.i && r.ssid === n.ssid && (r.bssid ?? "") === pinKey(n.bssid));
  const refusedSsids = new Set((wifi?.refused ?? []).map((r) => r.ssid));
  const draftKey = (n: { i: number; ssid: string; bssid: string }) => `${n.i}\u0000${n.ssid}\u0000${n.bssid}`;
  function typeFix(n: { i: number; ssid: string; bssid: string }, psk: string) {
    const k = draftKey(n);
    // Unchanged since WiFi read the password it tried: not since the page's
    // own read, which may already hold a newer one WiFi has not tried yet.
    setFix((f) => ({ ...f, [k]: { psk, rev: f[k]?.rev ?? refusedOf(n)?.rev ?? rev } }));
  }
  const authOf = (ssid: string) => scan?.results.find((r) => r.ssid === ssid)?.auth;
  const KEY_HINT = "This is the 64-digit key, not the password. WPA3 networks need the password itself.";
  const keyHint = (ssid: string, psk: string) => isKey(psk) && (wpa3(authOf(ssid)) || refusedSsids.has(ssid)) ? KEY_HINT : "";
  // The slot still holds the network shown, and its password was not
  // changed since `r` (another admin's fix must not be lost).
  const slotExpect = (i: number, ssid: string, bssid: string, r: string | null): Record<string, unknown> => ({
    [`ssid${i}`]: ssid, [`bssid${i}`]: bssid || null, ...(r ? { [`psk${i}`]: "********" } : {}),
  });
  async function savePsk(n: { i: number; ssid: string; bssid: string }) {
    const { i, ssid, bssid } = n;
    const k = draftKey(n);
    const psk = fix[k]?.psk ?? "";
    const r = fix[k]?.rev ?? null;
    setSavingFix((p) => new Set(p).add(k));
    // Only if the slot still holds the network shown here, checked by the
    // device as it writes: someone else may have replaced it meanwhile, and
    // their network keeps its password.
    const res = await save({ [`psk${i}`]: psk }, `New password for ${ssid} saved; connecting…`, slotExpect(i, ssid, bssid, r), r);
    // The draft is cleared once saved, and after a conflict too: it was typed
    // for a password that is no longer there.
    setSavingFix((p) => { const o = new Set(p); o.delete(k); return o; });
    if (res !== "error") setFix((f) => { if (f[k]?.psk !== psk) return f; const o = { ...f }; delete o[k]; return o; });
  }
  // A pin WiFi cannot read is fixed in place: Forget and Join again would
  // drop it, and the slot would then join any AP of that name.
  async function savePin(n: { i: number; ssid: string; bssid: string }, pin: string | null, done: string) {
    const k = draftKey(n);
    setSavingFix((p) => new Set(p).add(k));
    const res = await save({ [`bssid${n.i}`]: pin }, done, slotExpect(n.i, n.ssid, n.bssid, null));
    setSavingFix((p) => { const o = new Set(p); o.delete(k); return o; });
    if (res !== "error") setPinFix((f) => { const o = { ...f }; delete o[k]; return o; });
  }
  const kind = wifi?.state === "connected" ? "ok" : wifi?.state === "backoff" || (wifi?.reason.code ?? 0) ? "bad" : "warn";

  return (
    <>
      <h1>WiFi</h1>
      <div class="grid">
        <section class="card">
          <h2>Connection <Badge kind={kind}>{wifi?.state ?? "…"}</Badge></h2>
          {wifi && (
            <>
              {wifi.ssid && <Row k="Network">{wifi.ssid} <span class="muted">(slot {(wifi.network_slot ?? wifi.network_index ?? 0) + 1})</span></Row>}
              {wifi.bssid && <Row k="BSSID"><span class="mono">{wifi.bssid}</span> <span class="muted">ch {wifi.channel} · {wifi.rssi} dBm</span></Row>}
              {wifi.ip && <Row k="IP">{wifi.ip} <span class="muted">/ {wifi.netmask} via {wifi.gateway}</span></Row>}
              <Row k="Hostname">{wifi.hostname}</Row>
              <Row k="Last reason">{wifi.reason.code ? <span class="mono">{wifi.reason.text} [{wifi.reason.code}]</span> : <span class="muted">–</span>}</Row>
              {wifi.backoff_ms !== undefined && <Row k="Retry in">{wifi.portal.hold ? "paused while the setup network is in use" : <>{Math.ceil(wifi.backoff_ms / 1000)} s <span class="muted">(attempt {wifi.attempt})</span></>}</Row>}
              <Row k="Counters">{wifi.connect_count ?? 0} connects · {wifi.disconnect_count ?? 0} disconnects</Row>
              <Row k="Setup portal">{wifi.portal.active ? <><Badge kind="warn">on</Badge> {wifi.portal.ssid}{wifi.portal.ip ? ` · ${wifi.portal.ip}` : ""}{wifi.portal.clients ? ` · ${wifi.portal.clients} client(s)` : ""}</> : <span class="muted">off</span>}</Row>
              <div class="row" style="margin-top:.5rem">
                <label><input type="checkbox" checked={wifi.sta_enabled} onChange={(e) => void save({ sta_enabled: (e.target as HTMLInputElement).checked }, "Station mode updated.")} /> station enabled</label>
              </div>
            </>
          )}
        </section>

        <section class="card">
          <h2>Join a network</h2>
          <form onSubmit={submitJoin} autocomplete="off">
            <div class="row">
              <input type="text" list="ssids" placeholder="Network (SSID)" required value={join.ssid} onInput={(e) => setJoin({ ...join, ssid: (e.target as HTMLInputElement).value })} />
              <datalist id="ssids">{scan?.results.map((r) => <option key={r.bssid} value={r.ssid} />)}</datalist>
              <input type="password" placeholder="Password (empty = open)" value={join.psk} onInput={(e) => setJoin({ ...join, psk: (e.target as HTMLInputElement).value })} />
            </div>
            <Msg kind="warn" text={keyHint(join.ssid, join.psk)} />
            <div class="row">
              <label>slot <select value={join.slot} onChange={(e) => setJoin({ ...join, slot: Number((e.target as HTMLSelectElement).value) })}>{SLOTS.map((i) => <option key={i} value={i}>{i + 1}{nets[i]?.ssid ? ` (${nets[i].ssid})` : " (free)"}</option>)}</select></label>
              <button class="primary" type="submit">Save &amp; connect</button>
              <button type="button" onClick={doScan} disabled={scanning}>{scanning ? "Scanning…" : "Scan"}</button>
            </div>
          </form>
          <Msg text={msg} />
          <Msg text={ok} kind="ok" />
          {scan && scan.results.length > 0 && (
            <>
              <h3>Nearby {scan.age_s !== null && <span class="muted" style="text-transform:none;letter-spacing:0">· {scan.age_s}s ago</span>}</h3>
              <table>
                <thead><tr><th>SSID</th><th>Signal</th><th>Ch</th><th>Security</th></tr></thead>
                <tbody>
                  {[...scan.results].sort((a, b) => b.rssi - a.rssi).map((r) => (
                    <tr key={r.bssid} class="click" onClick={() => setJoin({ ...join, ssid: r.ssid })} title={r.bssid}>
                      <td>{r.ssid || <i class="muted">(hidden)</i>}</td><td>{r.rssi} dBm</td><td>{r.channel}</td><td>{r.auth}</td>
                    </tr>
                  ))}
                </tbody>
              </table>
            </>
          )}
        </section>

        <section class="card">
          <h2>Saved networks</h2>
          <p class="muted small">Tried in order; the device falls back to the next slot when one fails.</p>
          <table>
            <thead><tr><th>#</th><th>SSID</th><th>Password</th><th></th></tr></thead>
            <tbody>
              {nets.map((n) => (
                <Fragment key={n.i}>
                  <tr class={(wifi?.network_slot ?? wifi?.network_index) === n.i && wifi?.state === "connected" ? "sel" : ""}>
                    <td>{n.i + 1}</td>
                    <td>{n.ssid || <span class="muted">–</span>}{n.bssid && <div class="mono small muted">{n.bssid}</div>}</td>
                    <td>{n.ssid ? (n.psk ? "••••••••" : <span class="muted">open</span>) : ""}</td>
                    <td>{n.ssid && <ConfirmButton ask={`Forget ${n.ssid}?`} target={`${n.i}\u0000${n.bssid}\u0000${rev ?? ""}`} onConfirm={() => void save({ [`ssid${n.i}`]: null, [`psk${n.i}`]: null, [`bssid${n.i}`]: null }, `Forgot ${n.ssid}.`, slotExpect(n.i, n.ssid, n.bssid, rev), rev)}>Forget</ConfirmButton>}</td>
                  </tr>
                  {n.ssid && wifi?.bad_pin?.includes(n.i) && pinUnreadable(n.bssid) && (
                    <tr>
                      <td />
                      <td colSpan={3}>
                        <Msg kind="warn" text={`The BSSID pin of ${n.ssid} is not a valid aa:bb:cc:dd:ee:ff, so WiFi joins this network without it and may roam to another access point of that name. Enter the access point's BSSID:`} />
                        <form class="row" autocomplete="off" onSubmit={(e) => { e.preventDefault(); const pin = macKey(pinFix[draftKey(n)] ?? ""); if (pin) void savePin(n, pin, `Pin of ${n.ssid} saved; connecting…`); }}>
                          <input class="mono" placeholder="aa:bb:cc:dd:ee:ff" value={pinFix[draftKey(n)] ?? ""} disabled={savingFix.has(draftKey(n))} onInput={(e) => { const v = (e.target as HTMLInputElement).value; setPinFix((f) => ({ ...f, [draftKey(n)]: v })); }} />
                          <button class="primary" type="submit" disabled={!macKey(pinFix[draftKey(n)] ?? "") || savingFix.has(draftKey(n))}>Save pin</button>
                          <ConfirmButton ask={`Clear the pin of ${n.ssid}?`} target={`pin\u0000${draftKey(n)}\u0000${rev ?? ""}`} onConfirm={() => void savePin(n, null, `Pin of ${n.ssid} cleared.`)}>Clear pin</ConfirmButton>
                        </form>
                      </td>
                    </tr>
                  )}
                  {n.ssid && wifi?.pin_unread?.includes(n.i) && (
                    <tr>
                      <td />
                      <td colSpan={3}>
                        <Msg kind="warn" text={`The BSSID pin of ${n.ssid} could not be read, so WiFi leaves this network out until it can, and joins it without the pin if reading keeps failing. This page can repair or forget it only once the pin reads again. The device log has the error.`} />
                      </td>
                    </tr>
                  )}
                  {n.ssid && refusedOf(n) && (
                    <tr>
                      <td />
                      <td colSpan={3}>
                        <Msg kind="warn" text={refusedOf(n)?.key ? `${n.ssid} refused the saved key. ${KEY_HINT}` : `${n.ssid} refused the password. Enter the right one:`} />
                        <form class="row" autocomplete="off" onSubmit={(e) => { e.preventDefault(); void savePsk(n); }}>
                          <input type="password" autocomplete="new-password" placeholder={`Password for ${n.ssid}`} value={fix[draftKey(n)]?.psk ?? ""} disabled={savingFix.has(draftKey(n))} onInput={(e) => typeFix(n, (e.target as HTMLInputElement).value)} />
                          <button class="primary" type="submit" disabled={!fix[draftKey(n)]?.psk || savingFix.has(draftKey(n))}>Save &amp; connect</button>
                        </form>
                      </td>
                    </tr>
                  )}
                </Fragment>
              ))}
            </tbody>
          </table>
          <p class="muted small">Backoff, timeouts and the setup portal are under <a href={hrefFor("/config")} onClick={(e) => { e.preventDefault(); navigate("/config"); }}>Config → WiFi</a>.</p>
        </section>
      </div>
    </>
  );
}
