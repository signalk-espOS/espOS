// SPDX-FileCopyrightText: 2026 Dirk Wahrheit
// SPDX-License-Identifier: Apache-2.0
// Live log: the ring is fetched by sequence number; the `logs` SSE event
// says when there is more, so the page never polls.
import { useEffect, useRef, useState } from "preact/hooks";
import { get, put, useStore, logsSeqStore, linkStore, errText, fmtBytes, type LogsDoc } from "../api";
import { Msg } from "../app";

const LEVELS = ["none", "error", "warn", "info", "debug", "verbose"];

export function LogsPage() {
  const [lines, setLines] = useState<string[]>([]);
  const [next, setNext] = useState(0);
  const [stats, setStats] = useState<Pick<LogsDoc, "first" | "dropped" | "size" | "used"> | null>(null);
  const [filter, setFilter] = useState("");
  const [follow, setFollow] = useState(true);
  const [paused, setPaused] = useState(false);
  const [msg, setMsg] = useState("");
  const [lvl, setLvl] = useState({ tag: "*", level: "info" });
  const seq = useStore(logsSeqStore);
  const link = useStore(linkStore);
  const pre = useRef<HTMLPreElement>(null);
  const nextRef = useRef(0);
  // One read at a time: two reads from the same `after` would append the
  // same lines twice, and the second would measure its gap against the
  // first one's `next`.
  const busy = useRef(false);
  const again = useRef(false);
  const pausedRef = useRef(false);
  pausedRef.current = paused;
  const lost = useRef(false);
  // A reload asked for while a read runs or the page is paused waits here,
  // so it is neither lost nor turned into a plain read.
  const resetDue = useRef(false);
  // Catch-up reads chain themselves; leaving the page ends the chain.
  const mounted = useRef(true);

  async function fetchMore(force = false) {
    if (!mounted.current) return;
    if (force) resetDue.current = true;
    if (busy.current) { again.current = true; return; }
    busy.current = true;
    const reset = resetDue.current;
    resetDue.current = false;
    try {
      const want = reset ? 0 : nextRef.current;
      const d = await get<LogsDoc>(`/logs?after=${want - 1}&limit=1000`);
      if (!reset && d.next < want) {
        // The ring counts from 0 again (the device restarted): what the
        // page holds belongs to the previous run.
        busy.current = false;
        await fetchMore(true);
        return;
      }
      setStats({ first: d.first, dropped: d.dropped, size: d.size, used: d.used });
      const missed = d.gap && !reset ? d.from - want : 0;
      const gapLine = missed > 0 ? [`-- ${missed} line(s) missed (ring overwritten) --`] : [];
      if (reset) setLines(d.lines);
      else if (gapLine.length || d.lines.length) setLines((l) => [...l, ...gapLine, ...d.lines].slice(-3000));
      // `next` is taken before the lines are streamed, and lines logged
      // meanwhile come along too; count from what arrived so they are not
      // asked for twice.
      const n = d.lines.length ? d.from + d.lines.length : d.next;
      nextRef.current = n;
      setNext(n);
      // A batch is capped at 1000 lines; read on until caught up.
      if (n < d.next && n > want) again.current = true;
    } catch (e) {
      if (reset) resetDue.current = true;
      setMsg(errText(e));
    }
    busy.current = false;
    if (again.current && !pausedRef.current) { again.current = false; void fetchMore(); }
  }
  // fetchMore reads only refs and state setters, so the closure from any
  // render is as good as the latest one.
  // eslint-disable-next-line react-hooks/exhaustive-deps
  useEffect(() => { void fetchMore(true); return () => { mounted.current = false; }; }, []);
  // A lower sequence than the page holds is either an event that was
  // overtaken by the last read or a restarted device; the read tells which.
  // eslint-disable-next-line react-hooks/exhaustive-deps
  useEffect(() => { if (!paused && (resetDue.current || (seq !== undefined && seq !== nextRef.current))) void fetchMore(); }, [seq, paused]);
  // The event stream drops while the device restarts, and a new run can
  // have logged more lines than the page held, so a reconnect reloads the
  // ring rather than trusting the sequence numbers.
  // eslint-disable-next-line react-hooks/exhaustive-deps
  useEffect(() => { if (link === "lost") lost.current = true; else if (link === "open" && lost.current) { lost.current = false; resetDue.current = true; if (!pausedRef.current) void fetchMore(); } }, [link]);
  useEffect(() => { if (follow && pre.current) pre.current.scrollTop = pre.current.scrollHeight; }, [lines, follow]);

  const shown = filter ? lines.filter((l) => l.toLowerCase().includes(filter.toLowerCase())) : lines;
  async function applyLevel(e: Event) {
    e.preventDefault();
    try { await put("/logs/level", lvl); setMsg(""); } catch (err) { setMsg(errText(err)); }
  }
  function download() {
    const blob = new Blob([lines.join("\n") + "\n"], { type: "text/plain" });
    const a = document.createElement("a"); a.href = URL.createObjectURL(blob); a.download = "espos-log.txt"; a.click();
  }

  return (
    <>
      <h1>Logs</h1>
      <div class="row spread">
        <div class="row">
          <input type="search" placeholder="filter" value={filter} onInput={(e) => setFilter((e.target as HTMLInputElement).value)} />
          <label><input type="checkbox" checked={follow} onChange={(e) => setFollow((e.target as HTMLInputElement).checked)} /> follow</label>
          <button onClick={() => setPaused(!paused)}>{paused ? "Resume" : "Pause"}</button>
          <button onClick={() => setLines([])}>Clear</button>
          <button onClick={download}>Download</button>
        </div>
        <form class="row" onSubmit={applyLevel}>
          <input type="text" style="width:9rem" placeholder="tag or *" value={lvl.tag} onInput={(e) => setLvl({ ...lvl, tag: (e.target as HTMLInputElement).value })} />
          <select value={lvl.level} onChange={(e) => setLvl({ ...lvl, level: (e.target as HTMLSelectElement).value })}>{LEVELS.map((l) => <option key={l}>{l}</option>)}</select>
          <button type="submit">Set level</button>
        </form>
      </div>
      <Msg text={msg} />
      <pre class="log" ref={pre} onScroll={() => { const p = pre.current!; if (p.scrollTop + p.clientHeight < p.scrollHeight - 20 && follow) setFollow(false); }}>
        {shown.map((l, i) => <span key={i} class={l[0] ?? ""}>{l}{"\n"}</span>)}
        {!shown.length && <span class="muted">{filter ? "nothing matches" : "no lines yet"}</span>}
      </pre>
      <p class="muted small">
        {shown.length} line{shown.length === 1 ? "" : "s"} shown · seq {next}
        {stats && <> · ring {fmtBytes(stats.used)} of {fmtBytes(stats.size)} · {stats.dropped} overwritten</>}
        {paused && " · paused"}
      </p>
    </>
  );
}
