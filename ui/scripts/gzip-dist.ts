// SPDX-FileCopyrightText: 2026 Dirk Wahrheit
// SPDX-License-Identifier: Apache-2.0
// dist/ → components/espos_httpd/ui-dist/: every file gzipped (level 9) as
// <name>.gz, nothing else. The firmware serves <path>.gz with
// Content-Encoding: gzip; the LittleFS image is built from that directory by
// espos_project_ui_partition(), which lives in espos_httpd because the bundle
// ships inside that component -- a registry consumer gets it with the
// component and never sees this repo.
//
// CI rebuilds the bundle and diffs it against the committed one, so the
// output must depend on the input only, on any OS. node:zlib writes no file
// name and a zero mtime, but it puts the build machine's OS into gzip header
// byte 9 (0x0a on Windows, 0x03 on Linux and macOS): that byte is set to 0x03
// (Unix) on every platform.
import { promises as fs } from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";
import { gzipSync } from "node:zlib";

// fileURLToPath, not .pathname: on Windows .pathname is "/D:/...", which
// node:fs reads as D:\D:\..., and an escaped character such as a space in
// the checkout path would name a directory that does not exist.
const src = fileURLToPath(new URL("../dist/", import.meta.url));
const dst = fileURLToPath(new URL("../../components/espos_httpd/ui-dist/", import.meta.url));

async function walk(dir: string): Promise<string[]> {
  const out: string[] = [];
  for (const e of await fs.readdir(dir, { withFileTypes: true })) {
    const p = path.join(dir, e.name);
    if (e.isDirectory()) out.push(...(await walk(p)));
    else out.push(p);
  }
  return out;
}

await fs.rm(dst, { recursive: true, force: true });
let plain = 0, packed = 0;
for (const file of await walk(src)) {
  const rel = path.relative(src, file);
  const data = await fs.readFile(file);
  const gz = gzipSync(data, { level: 9 });
  gz[9] = 0x03; // gzip header OS field (RFC 1952): Unix
  const target = path.join(dst, rel + ".gz");
  await fs.mkdir(path.dirname(target), { recursive: true });
  await fs.writeFile(target, gz);
  plain += data.length; packed += gz.length;
  console.log(`${rel}  ${data.length} → ${gz.length}`);
}
console.log(`total ${plain} → ${packed} bytes gzipped`);
