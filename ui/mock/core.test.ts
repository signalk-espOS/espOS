// SPDX-FileCopyrightText: 2026 Dirk Wahrheit
// SPDX-License-Identifier: Apache-2.0
//
// The demo's promise: a read-only mock answers what a device would and
// changes nothing. `npm test` (node --test, no dependencies).
import { test } from "node:test";
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { createMock, DEV_PROFILE, READ_ONLY_MESSAGE, type Schema } from "./core.ts";

const schema = JSON.parse(readFileSync(new URL("./schema.json", import.meta.url), "utf8")) as Schema;
const json = { "content-type": "application/json" };

void test("a read-only mock refuses every write before any handler runs", async () => {
  const mock = createMock({ schema, readOnly: true });
  try {
    for (const [method, path] of [["POST", "/system/reboot"], ["POST", "/system/factory-reset"], ["PUT", "/config"],
      ["POST", "/wifi/scan"], ["POST", "/ota"], ["POST", "/sk/forget"], ["DELETE", "/system/coredump"],
      ["POST", "/auth/login"], ["PUT", "/logs/level"]] as const) {
      const r = await mock.handle({ method, path, headers: json, body: '{"wifi":{"ssid0":null}}' });
      assert.equal(r.status, 403, `${method} ${path}`);
      assert.equal((JSON.parse(r.body) as { message: string }).message, READ_ONLY_MESSAGE);
    }
    const cfg = await mock.handle({ method: "GET", path: "/config?ns=wifi", headers: {}, body: "" });
    assert.equal((JSON.parse(cfg.body) as { wifi: { ssid0: string } }).wifi.ssid0, DEV_PROFILE.networks[0]!.ssid);
  } finally {
    mock.close();
  }
});

void test("a read-only mock starts settled: joined, approved, streaming, no crash stored", async () => {
  const mock = createMock({ schema, readOnly: true });
  try {
    const get = async (path: string) => {
      const r = await mock.handle({ method: "GET", path, headers: {}, body: "" });
      return { status: r.status, body: r.body ? JSON.parse(r.body) as Record<string, unknown> : null };
    };
    assert.equal((await get("/wifi/status")).body?.["state"], "connected");
    const sk = (await get("/sk/status")).body as { token: { state: string }; ws: { connected: boolean } };
    assert.equal(sk.token.state, "approved");
    assert.equal(sk.ws.connected, true);
    assert.equal((await get("/system/coredump")).status, 404);
    assert.equal((await get("/auth/status")).body?.["required"], false);
  } finally {
    mock.close();
  }
});

void test("a profile decides which optional pages answer", async () => {
  const off = createMock({ schema, readOnly: true, profile: { ...DEV_PROFILE, ble: false, flow: false } });
  const on = createMock({ schema, readOnly: true });
  try {
    for (const path of ["/ble/status", "/flow"]) {
      assert.equal((await off.handle({ method: "GET", path, headers: {}, body: "" })).status, 404, path);
      assert.equal((await on.handle({ method: "GET", path, headers: {}, body: "" })).status, 200, path);
    }
  } finally {
    off.close();
    on.close();
  }
});

void test("the development mock still writes", async () => {
  const mock = createMock({ schema });
  try {
    const r = await mock.handle({ method: "PUT", path: "/config", headers: json, body: '{"wifi":{"ssid1":"Other"}}' });
    assert.equal(r.status, 200);
    assert.deepEqual((JSON.parse(r.body) as { changed: string[] }).changed, ["wifi.ssid1"]);
  } finally {
    mock.close();
  }
});

void test("a document with a U+0000 is malformed, as on the device", async () => {
  const mock = createMock({ schema });
  try {
    const config = async () => (await mock.handle({ method: "GET", path: "/config", headers: {}, body: "" })).body;
    for (const body of ['{"wifi":{"hostname":"a\\u0000b"}}', '{"wifi":{"host\\u0000name":"ab"}}']) {
      const before = await config();
      const r = await mock.handle({ method: "PUT", path: "/config", headers: json, body });
      assert.equal(r.status, 400, body);
      assert.equal((JSON.parse(r.body) as { message: string }).message, "malformed JSON");
      assert.equal(await config(), before, `${body} wrote nothing`);
    }
  } finally {
    mock.close();
  }
});

void test("a write with _expect goes through only while the precondition holds", async () => {
  const mock = createMock({ schema });
  try {
    const put = (doc: unknown, q = "") => mock.handle({ method: "PUT", path: `/config${q}`, headers: json, body: JSON.stringify(doc) });
    const ok = await put({ _expect: { wifi: { ssid1: null } }, wifi: { ssid1: "Other" } });
    assert.equal(ok.status, 200);
    const stale = await put({ _expect: { wifi: { ssid1: null } }, wifi: { ssid1: "Third" } });
    assert.equal(stale.status, 409);
    assert.deepEqual(JSON.parse(stale.body), { error: "conflict", message: "has changed", path: "wifi.ssid1" });
    const cfg = await mock.handle({ method: "GET", path: "/config?ns=wifi", headers: {}, body: "" });
    assert.equal((JSON.parse(cfg.body) as { wifi: { ssid1: string } }).wifi.ssid1, "Other");
    assert.equal((await put({ _expect: { wifi: { psk1: "guess" } } }, "?mode=fit")).status, 400);
    // A secret can be expected unchanged since a revision, and no other way.
    assert.equal((await put({ _expect: { wifi: { psk1: "********" } } })).status, 400);
    const read = await mock.handle({ method: "GET", path: "/config?ns=wifi&rev=1", headers: {}, body: "" });
    const rev = (JSON.parse(read.body) as { _rev: string })._rev;
    assert.match(rev, /^[0-9a-f]{8}-\d+$/);
    const fix = { _expect: { _rev: rev, wifi: { psk1: "********" } }, wifi: { psk1: "fixed-pw" } };
    assert.equal((await put(fix)).status, 200);
    const again = await put(fix);
    assert.equal(again.status, 409);
    assert.deepEqual(JSON.parse(again.body), { error: "conflict", message: "has changed", path: "wifi.psk1" });
    // Writing the same password again is no change: a revision taken before it holds.
    const now = JSON.parse((await mock.handle({ method: "GET", path: "/config?ns=wifi&rev=1", headers: {}, body: "" })).body) as { _rev: string };
    const same = await put({ wifi: { psk1: "fixed-pw" } });
    assert.equal(same.status, 200);
    assert.deepEqual((JSON.parse(same.body) as { changed: string[] }).changed, ["wifi.psk1"]);   // a guess is not told
    assert.equal((await put({ _expect: { _rev: now._rev, wifi: { psk1: "********" } } })).status, 200);
    const otherBoot = `${rev[0] === "0" ? "1" : "0"}${rev.slice(1)}`;
    assert.equal((await put({ _expect: { _rev: otherBoot, wifi: { psk1: "********" } } })).status, 409);
    // A factory reset counts as a write of every key.
    const before = JSON.parse((await mock.handle({ method: "GET", path: "/config?ns=wifi&rev=1", headers: {}, body: "" })).body) as { _rev: string };
    await mock.handle({ method: "POST", path: "/system/factory-reset", headers: json, body: "{}" });
    assert.equal((await put({ _expect: { _rev: before._rev, wifi: { psk0: "********" } } })).status, 409);
    assert.equal((await put({ _expect: { app: { cal_table: "###" } } }, "?mode=fit")).status, 400);
    assert.equal((await put({ app: { cal_table: "Zg" } })).status, 200);
    assert.equal((await put({ _expect: { app: { cal_table: "Zg==" } } })).status, 200);
    assert.equal((await put({ _expect: { app: { cal_table: "Zw==" } } })).status, 409);
    assert.equal((await put({ app: { cal_table: "Zg8=x" } })).status, 400);
    assert.equal((await put({ app: { scale: 0.3 } })).status, 200);
    assert.equal((await put({ _expect: { app: { scale: 0.30000000000000004 } } })).status, 200);
  } finally {
    mock.close();
  }
});

void test("an import previews, then applies what fits and lists the rest", async () => {
  const mock = createMock({ schema });
  try {
    const doc = JSON.stringify({ _meta: { app: "other" }, nope: {}, app: { label: "fitted", mode: "off" } });
    const put = async (q: string) => {
      const r = await mock.handle({ method: "PUT", path: `/config${q}`, headers: json, body: doc });
      return { status: r.status, body: JSON.parse(r.body) as { changed: string[]; skipped?: { path: string }[]; dry_run?: boolean; errors?: unknown[] } };
    };
    const label = async () => {
      const r = await mock.handle({ method: "GET", path: "/config?ns=app", headers: {}, body: "" });
      return (JSON.parse(r.body) as { app: { label: string } }).app.label;
    };
    const strict = await put("");
    assert.equal(strict.status, 400);
    assert.equal(strict.body.errors?.length, 2);
    const dry = await put("?mode=fit&dry_run=1");
    assert.equal(dry.status, 200);
    assert.equal(dry.body.dry_run, true);
    assert.deepEqual(dry.body.changed, ["app.label"]);
    assert.deepEqual(dry.body.skipped?.map((s) => s.path), ["nope", "app.mode"]);
    assert.equal(await label(), "espOS device");
    const fit = await put("?mode=fit");
    assert.deepEqual(fit.body.changed, ["app.label"]);
    assert.equal(fit.body.dry_run, undefined);
    assert.equal(await label(), "fitted");
    assert.equal((await put("?mode=loose")).status, 400);
  } finally {
    mock.close();
  }
});

void test("a request with a body is authenticated once, before it is read", async () => {
  const mock = createMock({ schema });
  try {
    const set = await mock.handle({ method: "PUT", path: "/config", headers: json, body: '{"httpd":{"api_key":"k"}}' });
    assert.equal(set.status, 200);
    const refused = mock.admit({ method: "PUT", path: "/config", headers: json });
    assert.ok(typeof refused !== "function");
    assert.equal(refused.status, 401);
    assert.equal(refused.headers["Connection"], "close");
    assert.equal(typeof mock.admit({ method: "POST", path: "/auth/login", headers: json }), "function");
    const broken = mock.admit({ method: "PUT", path: "//", headers: json });
    assert.ok(typeof broken !== "function");
    assert.equal(broken.status, 500);
    // A good key admitted before four wrong ones does not clear their count when its body arrives.
    const upload = mock.admit({ method: "PUT", path: "/config", headers: { ...json, authorization: "Bearer k" } });
    assert.equal(typeof upload, "function");
    const wrong = { method: "GET", path: "/config", headers: { authorization: "Bearer nope" }, body: "" };
    for (let i = 0; i < 4; i++) assert.equal((await mock.handle(wrong)).status, 401);
    if (typeof upload === "function") assert.equal((await upload('{"wifi":{"ssid1":"Other"}}')).status, 200);
    assert.equal((await mock.handle(wrong)).status, 401); // the fifth wrong key starts the lockout
    assert.equal((await mock.handle(wrong)).status, 429);
  } finally {
    mock.close();
  }
});

void test("an admission lapses when the key changes before the body arrives", async () => {
  const mock = createMock({ schema });
  try {
    await mock.handle({ method: "PUT", path: "/config", headers: json, body: '{"httpd":{"api_key":"k"}}' });
    const old = { ...json, authorization: "Bearer k" };
    const paused = mock.admit({ method: "PUT", path: "/config", headers: old });
    assert.equal(typeof paused, "function");
    const rekey = await mock.handle({ method: "PUT", path: "/config", headers: old, body: '{"httpd":{"api_key":"k2"}}' });
    assert.equal(rekey.status, 200);
    if (typeof paused === "function") assert.equal((await paused('{"httpd":{"api_key":"k3"}}')).status, 401);
    // and a cookie admission lapses with its session
    const login = await mock.handle({ method: "POST", path: "/auth/login", headers: json, body: '{"key":"k2"}' });
    assert.equal(login.status, 204);
    const cookie = { ...json, cookie: (login.headers["Set-Cookie"] ?? "").split(";")[0], origin: "http://127.0.0.1", host: "127.0.0.1" };
    const viaCookie = mock.admit({ method: "PUT", path: "/config", headers: cookie });
    assert.equal(typeof viaCookie, "function");
    assert.equal((await mock.handle({ method: "POST", path: "/auth/logout", headers: cookie, body: "" })).status, 204);
    if (typeof viaCookie === "function") assert.equal((await viaCookie('{"wifi":{"ssid1":"Other"}}')).status, 401);
  } finally {
    mock.close();
  }
});

void test("system/info carries the profile's links, and none when the profile has none", async () => {
  const info = async (profile: typeof DEV_PROFILE) => {
    const mock = createMock({ schema, readOnly: true, profile });
    try {
      const r = await mock.handle({ method: "GET", path: "/system/info", headers: {}, body: "" });
      return JSON.parse(r.body) as { links?: Record<string, string> };
    } finally {
      mock.close();
    }
  };
  assert.deepEqual((await info(DEV_PROFILE)).links, DEV_PROFILE.links);
  const bare = { ...DEV_PROFILE };
  delete bare.links;
  assert.ok(!("links" in await info(bare)));
  // Empty strings are left out as the device leaves them out, and with none left so is the object.
  assert.deepEqual((await info({ ...DEV_PROFILE, links: { project: "", docs: "https://example.org/manual" } })).links,
    { docs: "https://example.org/manual" });
  assert.ok(!("links" in await info({ ...DEV_PROFILE, links: { project: "" } })));
  assert.ok(!("links" in await info({ ...DEV_PROFILE, links: {} })));
});

void test("an open device refuses a Host that names another site", async () => {
  const mock = createMock({ schema });
  try {
    const at = (host: string) => mock.handle({ method: "GET", path: "/config", headers: { host }, body: "" });
    for (const host of ["192.168.4.1", "127.0.0.1:8484", "localhost", "espos-1a2b.local", "[fe80::1]"]) assert.equal((await at(host)).status, 200, host);
    const foreign = await at("attacker.example:80");
    assert.equal(foreign.status, 403);
    assert.equal((JSON.parse(foreign.body) as { error?: string }).error, "forbidden_host");
    assert.equal((await mock.handle({ method: "GET", path: "/system/ping", headers: { host: "attacker.example" }, body: "" })).status, 200); // public
  } finally {
    mock.close();
  }
});
