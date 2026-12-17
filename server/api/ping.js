// POST /api/ping?t=DEVICE_TOKEN  - device heartbeat; replies with a firmware offer.
import { isDevice, deny, json, readJson } from "../lib/auth.js";
import { loadConfig } from "../lib/config.js";
import { dbPut, dbConfigured } from "../lib/db.js";

export default async function handler(req, res) {
  if (req.method !== "POST" || !isDevice(req)) return deny(res);
  let info = {};
  try {
    const body = await readJson(req);
    // keep only small, known fields
    for (const k of ["fw", "uptime", "rssi", "heap", "screen", "ip", "reset", "err"]) {
      if (k in body) info[k] = typeof body[k] === "string" ? body[k].slice(0, 200) : body[k];
    }
  } catch {
    info = { err: "bad heartbeat body" };
  }
  if (dbConfigured()) {
    await dbPut("device", "main", info).catch((e) =>
      console.error("heartbeat save failed", e.message)
    );
  }
  const { firmware } = await loadConfig();
  if (!(firmware.version && firmware.url && firmware.md5)) return json(res, { firmware: null });
  // Links to this server's /api/firmware need the device token, which is
  // added here so it never sits in the saved settings.
  const url = new URL(firmware.url);
  if (url.pathname === "/api/firmware") url.searchParams.set("t", process.env.DEVICE_TOKEN);
  json(res, { firmware: { ...firmware, url: url.toString() } });
}
