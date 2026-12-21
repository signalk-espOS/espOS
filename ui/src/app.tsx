// SPDX-FileCopyrightText: 2026 Dirk Wahrheit
// SPDX-License-Identifier: Apache-2.0
// Shell: nav + a hand-rolled history router (no router dependency).
import { Fragment } from "preact";
import { useEffect, useRef, useState } from "preact/hooks";
import { authStore, fwLinksStore, linkStore, loadFwLinks, logout, useStore, webUrl, wifiStore, skStore, type FirmwareLinks } from "./api";
import type { Route } from "./routes";
import { currentPath, hrefFor, navigate, onPathChange } from "./router";

export { hrefFor, navigate };

function usePath(): string {
  const [p, setP] = useState(currentPath());
  useEffect(() => onPathChange(() => setP(currentPath())), []);
  return p;
}

export function App({ routes }: { routes: Route[] }) {
  const path = usePath();
  const route = routes.find((r) => r.path === path) ?? routes[0]!;
  const link = useStore(linkStore);
  const wifi = useStore(wifiStore);
  const sk = useStore(skStore);
  const auth = useStore(authStore);
  const help = webUrl(useStore(fwLinksStore)?.docs);
  const Page = route.page;
  useEffect(() => { document.title = `${route.title} · espOS`; }, [route]);
  // The links are fixed at build time: read once, shared with the Status
  // page's own read of /system/info. After a failed read, try again when the
  // event stream connects or the page changes. When the stream comes back
  // after it was lost, read them again: the device may have rebooted into
  // another firmware (an OTA update) with other links.
  const prevLink = useRef(link);
  useEffect(() => {
    loadFwLinks(prevLink.current === "lost" && link === "open");
    prevLink.current = link;
  }, [link, route]);
  return (
    <>
      <header class="top">
        <a class="brand" href={hrefFor("/")} onClick={(e) => { e.preventDefault(); navigate("/"); }}>
          <span class="logo">◈</span> espOS <small>{wifi?.hostname ?? ""}</small>
        </a>
        <nav>
          {routes.map((r) => (
            <a key={r.path} href={hrefFor(r.path)} class={r === route ? "active" : ""} onClick={(e) => { e.preventDefault(); navigate(r.path); }}>
              {r.title}
              {r.path === "/wifi" && wifi && <Dot ok={wifi.state === "connected"} warn={wifi.state === "connecting" || wifi.state === "obtaining_ip"} />}
              {r.path === "/signalk" && sk && <Dot ok={sk.token.state === "approved" && !!sk.ws?.connected} warn={sk.token.state === "pending" || sk.token.state === "approved"} />}
            </a>
          ))}
        </nav>
        <span class={`link link-${link ?? "connecting"}`} title="live connection to the device">
          {link === "open" ? "live" : link === "lost" ? "reconnecting…" : "connecting…"}
        </span>
        {help && <a class="help" href={help} target="_blank" rel="noopener noreferrer" title="this firmware's documentation">Help</a>}
        {auth === "ok" && <a class="logout" href="#" title="end this login session" onClick={(e) => { e.preventDefault(); void logout(); }}>Log out</a>}
      </header>
      <main>
        <Page />
      </main>
    </>
  );
}

export function Dot({ ok, warn }: { ok: boolean; warn?: boolean }) {
  return <span class={`dot ${ok ? "ok" : warn ? "warn" : "bad"}`} />;
}

// ---- small shared widgets
export function Badge({ kind, children }: { kind: "ok" | "warn" | "bad" | "muted"; children: preact.ComponentChildren }) {
  return <span class={`badge ${kind}`}>{children}</span>;
}
export function Row({ k, children }: { k: string; children: preact.ComponentChildren }) {
  return (
    <div class="kv">
      <span class="k">{k}</span>
      <span class="v">{children}</span>
    </div>
  );
}
const LINK_LABELS: [keyof FirmwareLinks, string][] = [["project", "Project"], ["docs", "Documentation"], ["support", "Support"]];
/** The firmware's own links (CONFIG_ESPOS_*_URL), in a new tab; nothing at
 *  all when it set none, so such a firmware's page is unchanged. */
export function LinksRow({ links }: { links: FirmwareLinks | undefined }) {
  const items = LINK_LABELS.flatMap(([k, label]) => { const href = webUrl(links?.[k]); return href ? [{ k, label, href }] : []; });
  if (!items.length) return null;
  return (
    <Row k="Links">
      {items.map((it, n) => (
        <Fragment key={it.k}>
          {n > 0 && <span class="muted"> · </span>}
          <a href={it.href} target="_blank" rel="noopener noreferrer">{it.label}</a>
        </Fragment>
      ))}
    </Row>
  );
}
/** A button that asks before it acts, without window.confirm(): the sheet a
 *  phone opens for a captive portal often shows no JS dialogs, and there
 *  confirm() returns false at once, so the action silently never happens
 *  (espOS #430). The first press turns the label into the question for a
 *  few seconds; a second press within them runs the action. */
export function ConfirmButton({ ask, target, onConfirm, children, class: cls = "danger", disabled, type = "button" }: {
  /** `target`: what the action acts on, when `ask` does not name it; a change disarms. */
  ask: string; target?: string; onConfirm: () => void; children: preact.ComponentChildren;
  class?: string; disabled?: boolean; type?: "button" | "submit";
}) {
  // Armed for one thing only, named by ask and target: once either changes
  // the button reads as disarmed in that very render, so a press cannot act
  // on whatever replaced the thing it was armed for.
  const what = `${ask}\u0000${target ?? ""}`;
  const [armedFor, setArmedFor] = useState<string | null>(null);
  const armed = armedFor === what;
  const setArmed = (on: boolean) => setArmedFor(on ? what : null);
  // And dropped on the change, so coming back to the old thing does not
  // find it armed still.
  useEffect(() => setArmedFor((prev) => (prev === what ? prev : null)), [what]);
  useEffect(() => {
    if (armedFor === null) return;
    // Clears only the arm it was set for, not one made since.
    const t = setTimeout(() => setArmedFor((prev) => (prev === armedFor ? null : prev)), 5000);
    return () => clearTimeout(t);
  }, [armedFor]);
  return (
    <button type={type} class={armed ? `${cls} armed` : cls} disabled={disabled} aria-live="polite"
      onClick={(e) => {
        e.preventDefault();
        // A submit button keeps the form's own checks (a URL field, for one).
        const form = e.currentTarget.form;
        if (type === "submit" && form && !form.reportValidity()) { setArmed(false); return; }
        if (armed) { setArmed(false); onConfirm(); } else setArmed(true);
      }}>
      {armed ? ask : children}
    </button>
  );
}
export function Msg({ text, kind = "bad" }: { text: string; kind?: "ok" | "bad" | "warn" }) {
  return text ? <div class={`msg ${kind}`}>{text}</div> : null;
}
export function useAsync<T>(fn: () => Promise<T>, deps: unknown[] = []): { data: T | undefined; error: string; reload: () => void; loading: boolean } {
  const [data, setData] = useState<T | undefined>(undefined);
  const [error, setError] = useState("");
  const [loading, setLoading] = useState(true);
  const [n, setN] = useState(0);
  useEffect(() => {
    let live = true;
    setLoading(true);
    fn().then((d) => { if (live) { setData(d); setError(""); } }, (e: unknown) => { if (live) setError(e instanceof Error ? e.message : String(e)); })
      .finally(() => { if (live) setLoading(false); });
    return () => { live = false; };
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [...deps, n]);
  return { data, error, reload: () => setN((x) => x + 1), loading };
}
