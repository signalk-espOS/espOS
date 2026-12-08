// SPDX-FileCopyrightText: 2026 Dirk Wahrheit
// SPDX-License-Identifier: Apache-2.0
//
// Entry point for any firmware's web UI, espOS's own included.
//
//   import { registerPage, mount } from "<espos>/ui/src/mount";
//   registerPage({ path: "/tanks", title: "Tanks", page: TanksPage });
//   void mount();
//
// See docs/ui.md.
import { render } from "preact";
import { useEffect, useState } from "preact/hooks";
import { App } from "./app";
import { authStore, bootstrapAuth, connectEvents, useStore } from "./api";
import { LoginPage } from "./pages/login";
import { allRoutes, resolveRoutes, staticRoutes, type Route } from "./routes";
import "./style.css";

export { registerPage, endpointExists } from "./routes";
export type { Route } from "./routes";

// Delays between further rounds of route probing while a gated page is
// missing; a firmware that lacks the component pays three extra 404s.
const RESOLVE_RETRY_MS = [2_000, 5_000, 10_000];

// The app, or the login page, as the device says (docs/security.md). Each
// time a session begins the app is mounted afresh — a new key on the pages'
// fetches, a new EventSource carrying the new cookie — rather than teaching
// every page to retry what it failed to load while logged out.
function Root() {
  const auth = useStore(authStore);
  const live = auth === "ok" || auth === "open";
  const [routes, setRoutes] = useState<Route[]>(() => staticRoutes());
  const [session, setSession] = useState(0);
  useEffect(() => {
    if (!live) return;
    connectEvents();
    setSession((n) => n + 1);
    // Paint the pages we already know about, then swap in the full list once
    // the gated ones have answered: a nav that grows, not a blank page.
    // espos_core starts the HTTP server before espos_sk and espos_ble register
    // their routes, so a page loaded in that window sees a 404 for a component
    // that is there. While a gated page is missing, ask again a few times.
    let stopped = false;
    let timer: ReturnType<typeof setTimeout> | undefined;
    const resolve = (attempt: number) => {
      void resolveRoutes().then((r) => {
        if (stopped) return;
        setRoutes(r);
        const wait = RESOLVE_RETRY_MS[attempt];
        if (wait !== undefined && r.length < allRoutes().length) timer = setTimeout(() => resolve(attempt + 1), wait);
      });
    };
    resolve(0);
    return () => {
      stopped = true;
      clearTimeout(timer);
    };
  }, [live]);
  // Only while the very first /auth/status is in flight, and only briefly:
  // bootstrapAuth() below cannot hang for ever (its fetch is bounded), so
  // this resolves. Returning null unbounded is how a device that could not
  // answer that one request showed a permanently black page.
  if (auth === undefined) return <p class="muted" style="padding:1rem">Loading…</p>;
  if (!live) return <LoginPage />;
  return <App key={session} routes={routes} />;
}

export function mount(el: HTMLElement | null = document.getElementById("app")): void {
  if (!el) throw new Error("mount: no #app element");
  render(<Root />, el);
  void bootstrapAuth();
}
