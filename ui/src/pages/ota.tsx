// SPDX-FileCopyrightText: 2026 Dirk Wahrheit
// SPDX-License-Identifier: Apache-2.0
import { useEffect, useRef, useState } from "preact/hooks";
import { get, put, post, useStore, otaStore, otaFreshStore, currentLinkEpoch, fwLinksStore, fmtBytes, fmtDuration, errText, type OtaStatus, type ConfigDoc, type PutResult } from "../api";
import { Badge, ConfirmButton, Row, LinksRow, Msg, hrefFor, navigate } from "../app";

const STATE_KIND: Record<OtaStatus["state"], "ok" | "warn" | "bad" | "muted"> = {
  idle: "muted", checking: "warn", available: "ok", downloading: "warn", verifying: "warn", ready: "ok", failed: "bad",
};

export function OtaPage() {
  const ota = useStore(otaStore);
  // The build the button showed: a check landing before the install runs may
  // pick another one, which the device then refuses instead of installing.
  const avail = ota?.available;
  // A snapshot from before a lost link may be another firmware's.
  const fresh = useStore(otaFreshStore) !== false;
  const links = useStore(fwLinksStore);
  const [cfg, setCfg] = useState<Record<string, unknown> | null>(null);
  const [msg, setMsg] = useState("");
  const [ok, setOk] = useState("");
  const okIsStep = useRef(false);
  const [url, setUrl] = useState("");
  const [manifest, setManifest] = useState({ manifest_url: "", channel: "stable" });

  const load = () => get<ConfigDoc>("/config?ns=ota").then((d) => {
    const c = d["ota"] ?? {};
    setCfg(c);
    setManifest({ manifest_url: (c["manifest_url"] as string) || "", channel: (c["channel"] as string) || "stable" });
  }, (e: unknown) => setMsg(errText(e)));
  useEffect(() => { void load(); if (!otaStore.value) { const epoch = currentLinkEpoch(); void get<OtaStatus>("/ota/status").then((d) => { if (currentLinkEpoch() !== epoch || otaStore.value) return; otaStore.set(d); otaFreshStore.set(true); }, () => undefined); } }, []);

  async function act(fn: () => Promise<unknown>, done: string, step = false) {
    setMsg(""); setOk("");
    try { await fn(); setOk(done); okIsStep.current = step; } catch (e) { setMsg(errText(e)); }
  }
  // "Installing…", "Checking…" and "Rolling back…" describe a step that the
  // Update card goes on to show; once the state or the running image moves on,
  // the banner is stale (and survives the reboot, since the page keeps running).
  // A saved-settings confirmation is not a step and stays.
  useEffect(() => { if (okIsStep.current) setOk(""); }, [ota?.state, ota?.running.version, ota?.running.slot]);
  const save = (patch: Record<string, unknown>, done: string) => act(async () => { const r = await put<PutResult>("/config", { ota: patch }); if (!r.changed.length) done = "No change."; await load(); }, done);

  const r = ota?.running;
  const busy = ota?.state === "checking" || ota?.state === "downloading" || ota?.state === "verifying" || ota?.state === "ready";
  const pct = ota && ota.progress.total > 0 ? Math.round((100 * ota.progress.received) / ota.progress.total) : null;

  return (
    <>
      <h1>OTA</h1>
      <Msg text={msg} />
      <Msg text={ok} kind="ok" />
      <div class="grid">
        <section class="card">
          <h2>Running firmware {r && (r.pending_verify ? <Badge kind="warn">pending verify</Badge> : r.rolled_back ? <Badge kind="bad">rolled back</Badge> : <Badge kind="ok">{r.image_state}</Badge>)}</h2>
          {r && (
            <>
              <Row k="Version">{r.project} {r.version} <span class="muted">· {r.target}</span></Row>
              <Row k="Built">{r.built} <span class="muted">· ESP-IDF {r.idf}</span></Row>
              <Row k="Slot">{r.slot} <span class="muted">· other: {r.other_slot} {r.other_version ? `(${r.other_version})` : "(empty)"}</span></Row>
              <LinksRow links={links} />
              {r.pending_verify && <Msg kind="warn" text="This image is not confirmed yet: it confirms itself once the network is up, or rolls back to the previous firmware after the rollback timeout." />}
              {r.rolled_back && <Msg kind="warn" text={`The last update (${r.other_version || "unknown version"}) failed to boot or to confirm and was rolled back.`} />}
              <div class="row" style="margin-top:.5rem">
                {r.pending_verify && <button class="primary" onClick={() => act(() => post("/ota/confirm"), "Image confirmed.")}>Confirm now</button>}
                {r.other_version && !r.rolled_back && (!r.layout || r.layout === "ab") && <ConfirmButton ask={`Reboot into ${r.other_version} and drop this one?`} onConfirm={() => void act(() => post("/ota/rollback"), "Rolling back…", true)}>Roll back to {r.other_version}</ConfirmButton>}
              </div>
            </>
          )}
        </section>

        <section class="card">
          <h2>Update {ota && <Badge kind={STATE_KIND[ota.state]}>{ota.state}</Badge>}</h2>
          {ota?.last_error && <Msg text={ota.last_error} />}
          {ota && (ota.state === "downloading" || ota.state === "verifying" || ota.state === "ready") && (
            <>
              <div class="bar"><span style={`width:${pct ?? 5}%`} /></div>
              <p class="small muted">{ota.state === "ready" ? "Installed — rebooting into the new firmware…" : `${fmtBytes(ota.progress.received)}${ota.progress.total ? ` of ${fmtBytes(ota.progress.total)} (${pct}%)` : ""}`}</p>
            </>
          )}
          {ota?.available ? (
            <>
              <Row k="Available">{ota.available.version} {ota.available.newer ? <Badge kind="ok">newer</Badge> : <Badge kind="muted">not newer</Badge>}</Row>
              {ota.available.notes && <Row k="Notes">{ota.available.notes}</Row>}
              <Row k="Image"><span class="mono small">{ota.available.url}</span>{ota.available.size ? <span class="muted"> · {fmtBytes(ota.available.size)}</span> : null}</Row>
              <div class="row" style="margin-top:.5rem">
                <ConfirmButton class="primary" disabled={busy || !fresh || !ota.available.expect || !ota.available.version} ask={`Install ${ota.available.version} and reboot?`} target={`${ota.available.version} ${ota.available.url}`} onConfirm={() => { if (avail) void act(() => post("/ota", { expect: { version: avail.version, url: avail.url } }), "Installing…", true); }}>Install {ota.available.version}</ConfirmButton>
                <button disabled={busy} onClick={() => act(() => post("/ota/check"), "Checking…", true)}>Check again</button>
              </div>
              {/* A page left open across a rollback talks to firmware that would ignore the build it names. */}
              {!ota.available.expect && <p class="small muted">The device now runs firmware this page was not loaded from. Reload the page to install.</p>}
            </>
          ) : (
            <div class="row">
              <button disabled={busy || (!manifest.manifest_url && cfg?.["manifest_src"] !== "signalk")} onClick={() => act(() => post("/ota/check"), "Checking…", true)}>Check for updates</button>
              {ota?.manifest.last_check_s !== null && ota?.manifest.last_check_s !== undefined && <span class="muted small">last check {fmtDuration(ota.manifest.last_check_s)} ago{ota.manifest.next_check_s !== null ? `, next in ${fmtDuration(ota.manifest.next_check_s)}` : ""}</span>}
            </div>
          )}
          <h3>From a URL</h3>
          <form class="row" onSubmit={(e) => e.preventDefault()}>
            <input type="url" placeholder="http(s)://…/espos.bin" style="min-width:20rem" value={url} onInput={(e) => setUrl((e.target as HTMLInputElement).value)} />
            <ConfirmButton class="" type="submit" disabled={busy || !url} ask="Install it and reboot?" target={url} onConfirm={() => void act(() => post("/ota", { url }), "Installing…", true)}>Install</ConfirmButton>
          </form>
        </section>

        <section class="card">
          <h2>Update source</h2>
          <form onSubmit={(e) => { e.preventDefault(); void save({ manifest_url: manifest.manifest_url || null, channel: manifest.channel || null }, "Update source saved."); }}>
            <div class="row"><input type="url" placeholder="https://…/manifest.json" style="min-width:20rem;flex:1" value={manifest.manifest_url} onInput={(e) => setManifest({ ...manifest, manifest_url: (e.target as HTMLInputElement).value })} /></div>
            <div class="row">
              <label>channel <input type="text" style="width:8rem" value={manifest.channel} onInput={(e) => setManifest({ ...manifest, channel: (e.target as HTMLInputElement).value })} /></label>
              <button type="submit">Save</button>
            </div>
          </form>
          <div class="row" style="margin-top:.5rem">
            <label><input type="checkbox" checked={!!cfg?.["auto_check"]} onChange={(e) => void save({ auto_check: (e.target as HTMLInputElement).checked }, "Saved.")} /> check automatically</label>
            <label><input type="checkbox" checked={!!cfg?.["auto_install"]} onChange={(e) => void save({ auto_install: (e.target as HTMLInputElement).checked }, "Saved.")} /> install automatically</label>
            <label><input type="checkbox" checked={!!cfg?.["allow_insecure"]} onChange={(e) => void save({ allow_insecure: (e.target as HTMLInputElement).checked }, "Saved.")} /> skip TLS certificate check</label>
          </div>
          <p class="muted small">Manifest format and signing: docs/ota.md. Check interval and rollback timeout are under <a href={hrefFor("/config")} onClick={(e) => { e.preventDefault(); navigate("/config"); }}>Config → Firmware updates</a>.</p>
        </section>
      </div>
    </>
  );
}
