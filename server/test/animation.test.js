import { test } from "node:test";
import assert from "node:assert/strict";
import { mkdtempSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { parseAnimation, decodeFrame } from "../lib/animation.js";
import { sanitizeConfig, DEFAULT_CONFIG } from "../lib/config.js";
import { buildScreens, encodeBundle, isBirthday } from "../lib/bundle.js";
import { decodeBundle, parseAnimation as parseInBrowser, animationFrameAt } from "../public/decode.js";

// A tiny 3-frame TKA1: solid red (RLE), raw gradient, solid blue (RLE).
function sampleAnimation() {
  const frames = [];
  const rle = (color) => {
    const b = Buffer.alloc(3 * 9);
    let n = 2048, o = 0;
    while (n > 0) { const run = Math.min(255, n); b.writeUInt8(run, o); b.writeUInt16LE(color, o + 1); o += 3; n -= run; }
    return b.subarray(0, o);
  };
  const raw = Buffer.alloc(4096);
  for (let i = 0; i < 2048; i++) raw.writeUInt16LE(i, i * 2);
  for (const [ms, enc, data] of [[100, 1, rle(0xf800)], [200, 0, raw], [300, 1, rle(0x001f)]]) {
    const h = Buffer.alloc(5);
    h.writeUInt16LE(ms, 0); h.writeUInt8(enc, 2); h.writeUInt16LE(data.length, 3);
    frames.push(h, data);
  }
  const head = Buffer.alloc(14);
  head.write("TKA1", 0, "ascii");
  head.writeUInt16LE(64, 4); head.writeUInt16LE(32, 6); head.writeUInt16LE(3, 8); head.writeUInt32LE(600, 10);
  return Buffer.concat([head, ...frames]);
}

test("TKA1 parse and decode", () => {
  const buf = sampleAnimation();
  const a = parseAnimation(buf);
  assert.equal(a.frames.length, 3);
  assert.equal(a.totalMs, 600);
  assert.ok(decodeFrame(buf, a.frames[0]).every((v) => v === 0xf800));
  assert.equal(decodeFrame(buf, a.frames[1])[2047], 2047);
  assert.throws(() => parseAnimation(buf.subarray(0, buf.length - 1)));
  // browser decoder agrees, and picks frames by time (looping)
  const b = parseInBrowser(new Uint8Array(buf));
  assert.equal(animationFrameAt(b, 50)[0], 0xf800);
  assert.equal(animationFrameAt(b, 150)[5], 5);
  assert.equal(animationFrameAt(b, 599)[0], 0x001f);
  assert.equal(animationFrameAt(b, 650)[0], 0xf800);
});

test("birthday screen: animation for fw 3+, still poster for older firmware", async () => {
  const dir = mkdtempSync(join(tmpdir(), "tka-"));
  writeFileSync(join(dir, "birthday.tka"), sampleAnimation());
  process.env.LOCAL_ASSETS = dir;
  const config = sanitizeConfig({ ...DEFAULT_CONFIG, screens: [{ id: "birthday", enabled: true }] });
  const now = new Date("2026-11-27T18:00:00Z"); // noon Central on his birthday

  const v3 = decodeBundle(new Uint8Array(encodeBundle(await buildScreens({ now, config, fw: 3 }), now)));
  const s3 = v3.screens.find((s) => s.id === "birthday");
  assert.equal(s3.kind, 1);
  assert.equal(s3.assetId, "birthday");
  assert.equal(s3.assetSize, sampleAnimation().length);
  assert.equal(v3.header.autoplayMinutes, 5);
  const night = new Date("2026-11-28T05:00:00Z"); // 11 pm Central on Nov 27
  const atNight = decodeBundle(new Uint8Array(encodeBundle(await buildScreens({ now: night, config, fw: 3 }), night)));
  assert.equal(atNight.header.autoplayMinutes, 0, "no autoplay overnight");

  const v2 = decodeBundle(new Uint8Array(encodeBundle(await buildScreens({ now, config, fw: 0 }), now)));
  const s2 = v2.screens.find((s) => s.id === "birthday");
  assert.equal(s2.kind, 0);
  assert.equal(s2.bg[0], 0x001f, "poster is the last frame when the animation is shorter than 130 frames");
  delete process.env.LOCAL_ASSETS;
});

test("birthday autoplay only on Nov 27 in his time zone", () => {
  const c = sanitizeConfig(DEFAULT_CONFIG);
  assert.equal(isBirthday(c, new Date("2026-11-27T12:00:00Z")), true); // 6 am CT Nov 27
  assert.equal(isBirthday(c, new Date("2026-11-28T03:00:00Z")), true); // 9 pm CT Nov 27
  assert.equal(isBirthday(c, new Date("2026-11-28T07:00:00Z")), false); // 1 am CT Nov 28
});

test("bell events: scheduled around 9:30 / 4:00 ET on trading days, kind 2 with play time", async () => {
  const { bellTimes } = await import("../lib/hours.js");
  const { bellEvents } = await import("../lib/bundle.js");
  // Tue Nov 24 2026: 9:30 ET = 14:30 UTC, 4:00 pm ET = 21:00 UTC
  const [open, close] = bellTimes(new Date("2026-11-24T12:00:00Z"));
  assert.equal(open.playAt, Date.UTC(2026, 10, 24, 14, 30) / 1000);
  assert.equal(close.playAt, Date.UTC(2026, 10, 24, 21, 0) / 1000);
  // Fri Nov 27 is an early close (1:00 pm ET = 18:00 UTC); Thanksgiving has none
  assert.equal(bellTimes(new Date("2026-11-27T12:00:00Z"))[1].playAt, Date.UTC(2026, 10, 27, 18, 0) / 1000);
  assert.deepEqual(bellTimes(new Date("2026-11-26T15:00:00Z")), []);

  const config = sanitizeConfig({ ...DEFAULT_CONFIG, screens: [{ id: "ticker", enabled: true }] });
  const quotes = { SPY: { pct: 0.8412 } };
  assert.equal((await bellEvents(config, new Date("2026-11-24T12:00:00Z"), quotes)).length, 0, "nothing at 7 am");
  const before = await bellEvents(config, new Date("2026-11-24T14:20:00Z"), quotes);
  assert.deepEqual(before.map((e) => e.id), ["bell-o"]);
  const atClose = await bellEvents(config, new Date("2026-11-24T20:55:00Z"), quotes);
  assert.deepEqual(atClose.map((e) => e.id), ["bell-c+0.84"]);
  const off = sanitizeConfig({ ...config, display: { ...config.display, bells: false } });
  assert.equal((await bellEvents(off, new Date("2026-11-24T14:20:00Z"), quotes)).length, 0);

  // encoded as kind 2, only for firmware 5+
  const now = new Date("2026-11-24T14:20:00Z");
  const v5 = decodeBundle(new Uint8Array(encodeBundle(await buildScreens({ now, config, fw: 5 }), now)));
  const ev = v5.screens.find((s) => s.kind === 2);
  assert.equal(ev.assetId, "bell-o");
  assert.equal(ev.playAt, open.playAt);
  const v4 = decodeBundle(new Uint8Array(encodeBundle(await buildScreens({ now, config, fw: 4 }), now)));
  assert.ok(!v4.screens.some((s) => s.kind === 2), "firmware 4 never sees events");
});

test("photos screen plays the photos asset; auto-rotation lasts one full ticker scroll", async () => {
  const dir = mkdtempSync(join(tmpdir(), "tka-"));
  writeFileSync(join(dir, "photos.tka"), sampleAnimation());
  process.env.LOCAL_ASSETS = dir;
  const { dwellFor } = await import("../lib/bundle.js");
  const base = {
    ...DEFAULT_CONFIG,
    screens: ["ticker", "indices", "photos", "since1968", "birthday", "message", "firm"].map((id, i) => ({ id, enabled: i < 3 })),
  };
  const now = new Date("2026-12-17T18:00:00Z");
  const auto = sanitizeConfig({ ...base, display: { ...DEFAULT_CONFIG.display, dwellAuto: true, scrollSpeed: 14 } });
  const built = await buildScreens({ now, config: auto, fw: 4 });
  const { header, screens } = decodeBundle(new Uint8Array(encodeBundle(built, now)));
  assert.deepEqual(screens.map((s) => s.id), ["ticker", "indices", "photos"]);
  assert.equal(screens[2].kind, 1);
  assert.equal(screens[2].assetId, "photos");
  const t = screens[0];
  assert.equal(header.dwell, Math.max(15, Math.ceil(t.stripW / 14) + 2), "one full scroll plus 2 s");
  // manual setting still wins when auto is off
  const manual = sanitizeConfig({ ...base, display: { ...DEFAULT_CONFIG.display, dwellSeconds: 25 } });
  assert.equal(dwellFor(manual, built.screens), 25);
  delete process.env.LOCAL_ASSETS;
});

test("firmware 6 gets per-screen times (format v2); older firmware keeps format v1", async () => {
  const dir = mkdtempSync(join(tmpdir(), "tka-"));
  writeFileSync(join(dir, "photos.tka"), sampleAnimation()); // 600 ms loop
  process.env.LOCAL_ASSETS = dir;
  const config = sanitizeConfig({
    ...DEFAULT_CONFIG,
    screens: ["ticker", "indices", "photos", "since1968", "birthday", "message", "firm"].map((id, i) => ({ id, enabled: i < 3 })),
    display: { ...DEFAULT_CONFIG.display, dwellAuto: true, scrollSpeed: 14, dwellStill: 12 },
  });
  const now = new Date("2026-12-17T18:00:00Z");
  const v6 = decodeBundle(new Uint8Array(encodeBundle(await buildScreens({ now, config, fw: 6 }), now)));
  assert.equal(v6.header.version, 2);
  const [ticker, indices, photos] = v6.screens;
  assert.equal(ticker.dwell, Math.max(5, Math.ceil(ticker.stripW / 14) + 2), "ticker: one full scroll");
  assert.equal(indices.dwell, 12, "still screen: dwellStill");
  assert.equal(photos.dwell, 5, "animation: one play-through (min 5 s)");
  assert.ok(v6.header.dwell > 0, "rotation switched on");

  const v4 = decodeBundle(new Uint8Array(encodeBundle(await buildScreens({ now, config, fw: 4 }), now)));
  assert.equal(v4.header.version, 1);
  assert.ok(v4.screens.every((s) => s.dwell === 0));

  const off = sanitizeConfig({ ...config, display: { ...config.display, dwellAuto: false, dwellSeconds: 0 } });
  const v6off = decodeBundle(new Uint8Array(encodeBundle(await buildScreens({ now, config: off, fw: 6 }), now)));
  assert.equal(v6off.header.dwell, 0, "no rotation");
  delete process.env.LOCAL_ASSETS;
});
