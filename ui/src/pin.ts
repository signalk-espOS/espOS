// SPDX-FileCopyrightText: 2026 Dirk Wahrheit
// SPDX-License-Identifier: Apache-2.0

// A stored BSSID pin as the firmware reads it (components/espos_wifi/src/
// wifi_bssid.c), which is how sscanf("%2x:...") read it in earlier releases:
// blanks before each octet, a sign may take a digit's place ("-1" wraps to
// ff), "0x" alone is 0, and text after the sixth octet is ignored. Returns
// the pin as aa:bb:cc:dd:ee:ff, or "" for none it can read.
const BLANK = " \t\n\v\f\r";
const HEX = "0123456789abcdef";

export function readStoredPin(b: string): string {
  let i = 0;
  const out: string[] = [];
  for (let k = 0; k < 6; k++) {
    if (k && b[i++] !== ":") return "";
    while (i < b.length && BLANK.includes(b[i]!)) i++;
    let width = 2, neg = false, v = 0;
    if (b[i] === "+" || b[i] === "-") { neg = b[i] === "-"; i++; width--; }
    if (width === 2 && b[i] === "0" && (b[i + 1] === "x" || b[i + 1] === "X")) {
      i += 2;
    } else {
      let n = 0;
      for (; n < width && i < b.length && HEX.includes(b[i]!.toLowerCase()); n++, i++) v = v * 16 + HEX.indexOf(b[i]!.toLowerCase());
      if (!n) return "";
    }
    out.push((((neg ? -v : v) % 256 + 256) % 256).toString(16).padStart(2, "0"));
  }
  return out.join(":");
}
